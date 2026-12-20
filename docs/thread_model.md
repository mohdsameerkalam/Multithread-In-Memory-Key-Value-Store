# Thread Model

## Purpose

This document defines the concurrency architecture. It is the authoritative reference for ownership, scheduling, cross-thread communication, synchronization, and deadlock avoidance.

See also:

- [Architecture](architecture.md)
- [Networking](networking.md)
- [Storage](storage.md)
- [Persistence](persistence.md)
- [Benchmarking](benchmarking.md)

## Core Decision

The current storage library uses sharded reader/writer locks and supports calls
from multiple benchmark or application threads. The production TCP adapter
executes commands synchronously on its single reactor thread. The actor-style
ownership model below is the next production scaling design and is intentionally
retained as a target architecture, not presented as already implemented.

In that target design, each worker owns a stable group of shards. This can
improve cache locality and move synchronization to bounded queues, but it
requires generation-safe asynchronous response delivery before it can replace
the current correct locking model.

## Thread Types

### Main Thread

Responsibilities:

- Process startup.
- Configuration.
- Thread orchestration.
- Signal registration.
- Shutdown coordination.

The main thread should not execute user commands after startup.

### IO Threads

Responsibilities:

- Own `epoll` loops.
- Accept connections.
- Read from sockets.
- Decode protocol frames.
- Assign per-connection sequence numbers.
- Route requests to workers.
- Receive worker responses.
- Flush responses to sockets in connection order.
- Enforce network backpressure.

IO threads do not mutate storage.

### Worker Threads

Responsibilities:

- Own shard groups.
- Execute commands.
- Apply storage mutations.
- Run TTL cleanup.
- Run eviction cleanup.
- Submit mutation records to WAL.
- Track per-worker metrics.

A worker is the only thread allowed to mutate its shards.

### WAL Thread

Responsibilities:

- Own WAL file descriptors.
- Assign global sequence numbers.
- Batch WAL records.
- Execute configured durability policy.
- Notify workers when mutation records are durable enough to apply or acknowledge.

### Snapshot Thread

Responsibilities:

- Coordinate checkpoint creation.
- Request WAL flush through checkpoint sequence.
- Coordinate worker snapshot barriers.
- Write snapshot files.
- Update manifest atomically.

### Metrics Thread

Responsibilities:

- Periodically aggregate per-thread counters.
- Export metrics.
- Avoid blocking IO and worker hot paths.

## Ownership Model

```mermaid
flowchart LR
    IO[IO Threads] -->|requests| W0[Worker 0]
    IO -->|requests| W1[Worker 1]
    IO -->|requests| WN[Worker N]

    W0 --> S0[Shard Group 0]
    W1 --> S1[Shard Group 1]
    WN --> SN[Shard Group N]

    W0 -->|mutation records| WAL[WAL Thread]
    W1 -->|mutation records| WAL
    WN -->|mutation records| WAL

    WAL -->|durability completion| W0
    WAL -->|durability completion| W1
    WAL -->|durability completion| WN
```

## Routing

Single-key commands are routed by key hash:

```text
hash = hash_key(key)
shard_id = hash % shard_count
worker_id = shard_id % worker_count
```

Routing must be deterministic for the life of the process. Dynamic shard movement is future work and must not be introduced in the first version.

## Queues

### IO to Worker

The IO-to-worker path is multi-producer, single-consumer:

- Producers: IO threads.
- Consumer: owning worker.

Required properties:

- Bounded capacity or memory accounting.
- Non-blocking or bounded blocking behavior.
- Metrics for queue depth and wait time.
- Safe shutdown behavior.

### Worker to IO

The worker-to-IO path returns responses to the IO thread that owns the connection.

Each response must include:

- Connection ID.
- Connection generation.
- Per-connection request sequence.
- Encoded or encodable response.

The connection generation prevents stale responses from being written to a reused connection ID.

### Worker to WAL

The worker-to-WAL path is multi-producer, single-consumer.

Each WAL submission includes:

- Worker ID.
- Shard ID.
- Command opcode.
- Mutation payload.
- Durability mode.
- Completion callback or completion token.

## Request Ordering

The first production version preserves response order per connection.

Internally, requests from one connection may execute on different workers and complete out of order. The IO thread must buffer completed responses until all prior sequence numbers have been emitted.

Why this decision:

- Simpler client behavior.
- Easier CLI implementation.
- Compatible with common pipelining expectations.
- Request IDs remain available for tracing and future out-of-order multiplexing.

## Locking Strategy

Storage operations do not require shard locks during normal command execution because shard ownership is single-threaded.

Synchronization remains in:

- Cross-thread queues.
- WAL completion signaling.
- Snapshot barriers.
- Metrics aggregation.
- Lifecycle state transitions.

Avoid global atomics on hot request paths. Prefer per-thread metrics and aggregation.

## Deadlock Avoidance

The design avoids storage deadlocks by prohibiting direct cross-worker shard locking.

Rules:

1. IO threads never wait while holding connection state needed by workers to complete.
2. Workers never synchronously call into IO threads.
3. Workers may wait for WAL completion only through a bounded, well-defined completion mechanism.
4. Snapshot barriers must define timeout and shutdown behavior.
5. Cross-shard commands must use coordinator messages, not nested locks.

## Multi-Key Commands

### MGET

`MGET` may span shards and workers.

Execution model:

1. Coordinator splits keys by owning worker.
2. Sub-requests are sent to relevant workers.
3. Results are gathered.
4. Final response preserves input key order.

`MGET` is not a transaction and does not guarantee a global point-in-time snapshot.

### MSET

The first production version supports atomic `MSET` only when all keys map to one shard group.

Cross-shard atomic `MSET` is rejected or explicitly treated as non-atomic only if the protocol exposes that mode. The default must be safe and clear.

## Background Work

Background services should not mutate storage directly.

Expiration and eviction are executed by worker threads as budgeted maintenance tasks:

- `max_expiration_keys_per_cycle`
- `max_expiration_time_us_per_cycle`
- `max_eviction_candidates_per_cycle`
- `max_eviction_time_us_per_cycle`

This keeps ownership simple and makes latency impact measurable.

## Snapshot Coordination

Snapshotting requires a consistency point.

Recommended first implementation:

1. Snapshot manager requests checkpoint.
2. WAL writer flushes through sequence `N`.
3. Workers enter snapshot barrier.
4. Shard state is serialized.
5. Workers resume.
6. Snapshot manifest records checkpoint sequence `N`.

If cooperative checkpointing is not ready, use stop-the-world snapshotting first. It is preferable to be correct and measurable than partially non-blocking and incorrect.

Milestone 7 implements the barrier as all-shard shared locks. Readers continue;
mutations pause only while an immutable owned view is copied. The checkpoint WAL
sequence is read while every shard is locked, then the locks are released before
WAL flush and disk serialization. This is a strict point-in-time view and avoids
iterator invalidation or object-lifetime races. See
[Milestone 7 snapshot persistence](milestone7_snapshot_persistence.md) for lock
ordering and shutdown behavior.

## Shutdown

Shutdown states:

1. Running.
2. Draining.
3. Stopping IO.
4. Stopping workers.
5. Flushing persistence.
6. Stopped.

Shutdown policy must define whether in-flight requests are:

- Completed.
- Failed with shutdown error.
- Dropped only after connection close.

The selected policy must be tested.

## Metrics

Required thread model metrics:

- Queue depth per worker.
- Queue wait time.
- Worker busy ratio.
- Worker idle time.
- Tasks completed per worker.
- Requests routed per IO thread.
- Responses delayed by ordering.
- WAL wait time per worker.
- Snapshot pause time.

See [Benchmarking](benchmarking.md).
