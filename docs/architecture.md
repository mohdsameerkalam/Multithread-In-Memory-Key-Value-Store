# Architecture

## Purpose

This project is a Linux-only, Modern C++20, in-memory key-value database intended to demonstrate production systems engineering. It is not a Redis clone. The design emphasizes explicit ownership, measurable performance, bounded resource usage, durable recovery, and clear extension points.

The first production-quality version targets a single-node database with:

- Binary protocol over non-blocking TCP.
- `epoll`-based IO.
- Worker-owned shard groups.
- Custom bucketized hash table.
- Size-class memory engine.
- TTL expiration.
- Single-key atomic operations.
- Write-ahead logging.
- Snapshot recovery.
- Bounded-memory eviction.
- Metrics, slow query logging, and reproducible benchmarks.

Future features such as replication, cluster mode, transactions, pub/sub, Bloom filters, and sorted sets are explicitly out of scope for the first version, but the module boundaries should not prevent them.

See also:

- [Roadmap](roadmap.md)
- [Thread Model](thread_model.md)
- [Networking](networking.md)
- [Storage](storage.md)
- [Persistence](persistence.md)
- [Benchmarking](benchmarking.md)
- [Coding Guidelines](coding_guidelines.md)

## Design Principles

### Correctness Before Peak Throughput

The architecture should be easy to reason about under concurrency, crashes, malformed input, and resource pressure. Performance matters, but correctness bugs in storage, WAL, recovery, or request ordering are unacceptable.

### Ownership Over Shared Mutation

Storage shards are owned by worker threads. IO threads do not directly mutate storage. Background services do not directly mutate storage. This reduces data races, lock contention, and cache-line movement.

### Bounded Resources

Every externally influenced resource must have limits:

- Connections.
- Frame size.
- Input buffers.
- Output buffers.
- In-flight requests.
- Memory usage.
- WAL pending bytes.
- Background maintenance budget.

### Benchmarks Are Part of the Feature

A feature is not complete until it has:

- Unit tests.
- Integration tests.
- A benchmark or stress test.
- Metrics that make behavior observable.
- Documentation describing expected behavior.

See [Benchmarking](benchmarking.md).

## System Overview

```mermaid
flowchart TB
    Client[Clients] --> IO[IO Threads<br/>epoll reactors]
    IO --> Codec[Binary Protocol Codec]
    Codec --> Router[Shard Router]

    Router --> Q0[Worker Queue 0]
    Router --> Q1[Worker Queue 1]
    Router --> QN[Worker Queue N]

    Q0 --> W0[Worker 0<br/>owns shard group]
    Q1 --> W1[Worker 1<br/>owns shard group]
    QN --> WN[Worker N<br/>owns shard group]

    W0 --> SG0[Shard Group 0<br/>hash table + TTL + eviction]
    W1 --> SG1[Shard Group 1]
    WN --> SGN[Shard Group N]

    W0 --> WALQ[WAL Submit Queue]
    W1 --> WALQ
    WN --> WALQ

    WALQ --> WAL[Global WAL Writer<br/>sequence numbers + batching]
    WAL --> Disk[(Disk)]

    SNAP[Snapshot Manager] --> WAL
    SNAP --> W0
    SNAP --> W1
    SNAP --> WN
    SNAP --> Disk

    Metrics[Metrics Aggregator] --> IO
    Metrics --> W0
    Metrics --> W1
    Metrics --> WN
```

## Major Runtime Components

### Server

The server module owns process lifecycle:

- Configuration loading.
- Startup sequencing.
- Thread creation.
- Signal handling.
- Graceful shutdown.
- Fatal error reporting.

Startup order:

1. Load and validate configuration.
2. Initialize logging.
3. Recover persisted state if enabled.
4. Create worker shard groups.
5. Start WAL writer if enabled.
6. Start snapshot manager if enabled.
7. Start metrics aggregator.
8. Start IO threads.
9. Begin accepting traffic.

Shutdown order:

1. Stop accepting new connections.
2. Stop reading new client requests.
3. Drain or reject in-flight requests according to shutdown mode.
4. Flush WAL if durability requires it.
5. Stop workers.
6. Stop background services.
7. Close files and sockets.

### Networking

The networking layer owns:

- Listener sockets.
- Accepted client sockets.
- Non-blocking reads and writes.
- Connection input and output buffers.
- Pipelining.
- Backpressure.
- Protocol framing handoff.

It must not know storage internals.

See [Networking](networking.md).

### Protocol

The protocol layer owns binary frame validation, request decoding, and response encoding.

Frame-level responsibilities:

- Magic/version validation.
- Opcode extraction.
- Request ID extraction.
- Body length validation.
- Maximum frame size enforcement.
- Pipelined frame decoding.
- Error response encoding.

The protocol must remain independent from the command executor.

### Router

The router maps requests to worker owners.

For single-key commands:

```text
hash = hash_key(key)
shard_id = hash % shard_count
worker_id = shard_id % worker_count
```

For batch commands:

- `MGET` may span workers and uses a coordinator.
- `MSET` is atomic only when all keys map to the same shard group in the first production version.

See [Thread Model](thread_model.md).

### Workers

Workers own shard groups and execute commands. A worker is the only thread allowed to mutate its shards.

Worker responsibilities:

- Dequeue requests.
- Execute command semantics.
- Submit mutation records to WAL when persistence is enabled.
- Apply storage changes.
- Run budgeted TTL cleanup.
- Run budgeted eviction cleanup.
- Record per-thread metrics.
- Return responses to IO threads.

### Storage

Storage is organized into shard groups. Each shard contains:

- Bucketized hash table.
- Object metadata.
- Expiration index.
- Eviction metadata.
- Memory manager integration.
- Shard-local metrics.

See [Storage](storage.md).

### Memory Engine

The memory engine provides size-class allocation for object headers, keys, and values. It is not intended to replace a general-purpose allocator everywhere.

First-version scope:

- Fixed size classes.
- Per-worker ownership.
- Free-list reuse.
- Large value fallback path.
- Allocation metrics.
- Fragmentation estimate.

Out of scope:

- Compaction.
- Object relocation.
- Lock-free global allocator.

### Persistence

Persistence consists of:

- Global WAL writer.
- WAL reader/replay.
- Snapshot writer.
- Snapshot reader.
- Manifest manager.
- Recovery manager.

The WAL writer assigns global sequence numbers. Recovery loads the latest valid snapshot, then replays contiguous WAL records after the snapshot checkpoint.

The implemented Milestone 7 path uses one active snapshot rather than the future
manifest/generation design. It captures all shards under shared locks, releases
them before serialization, atomically publishes a validated file, retains the
complete WAL, and strictly replays only sequences after its checkpoint.

See [Persistence](persistence.md).

### Expiration

Expiration is shard-local and worker-owned.

Expiration mechanisms:

- Lazy expiration on key access.
- Active expiration through budgeted worker maintenance cycles.

Background threads may schedule expiration work, but they must not directly delete objects from shards.

### Eviction

Milestone 8 implements a global logical memory limit with storage-authoritative,
version-validated candidates. Supported policies are:

- No eviction.
- Exact LRU recency.
- LFU with deterministic recency ties and operation-count decay.

Victim deletes and an incoming SET share one durable WAL record. See
[Milestone 8 memory management](milestone8_memory_management.md).

### Observability

The system exposes:

- Per-thread counters.
- Histograms.
- Slow query log.
- Storage statistics.
- Network statistics.
- WAL and recovery statistics.
- Benchmark result files.

Metrics should use per-thread buffers and periodic aggregation to avoid global hot atomics.

## Request Lifecycle

```mermaid
sequenceDiagram
    participant C as Client
    participant IO as IO Thread
    participant R as Router
    participant W as Owning Worker
    participant WAL as WAL Writer
    participant S as Shard
    participant O as Output Queue

    C->>IO: TCP bytes
    IO->>IO: Decode binary frames
    IO->>R: Resolve worker owner
    R->>W: Enqueue request

    alt Read command
        W->>S: Execute read
        S-->>W: Result
    else Mutation command
        W->>WAL: Submit WAL record if durable
        WAL-->>W: Sequence/durability completion
        W->>S: Apply mutation
        S-->>W: Result
    end

    W->>O: Response with connection sequence
    O->>IO: Return response
    IO->>C: Flush in order
```

## Command Set

Required commands:

- `GET`
- `SET`
- `DELETE`
- `EXISTS`
- `EXPIRE`
- `TTL`
- `MGET`
- `MSET`
- `INCR`
- `DECR`
- `CAS`

Semantics:

- Single-key commands are atomic because they execute on the owning worker.
- `CAS` is single-key only.
- `MGET` may span workers and is not a transaction.
- `MSET` is atomic only for single-shard batches in the first production version.
- Cross-shard atomic transactions are future work.

## Consistency Model

Within one server process:

- A single-key mutation is linearizable for that key.
- Requests from the same connection produce responses in request order.
- Cross-shard `MGET` returns a best-effort point-in-time collection, not a globally consistent snapshot.
- Durable acknowledgment semantics depend on configured persistence mode.

Persistence modes:

- `memory_only`: no durability.
- `wal_append`: acknowledged after WAL append to OS page cache.
- `group_commit`: acknowledged after batch sync.
- `always_fsync`: acknowledged after individual sync, mainly for testing and validation.

## Failure Model

The system should handle:

- Client disconnects.
- Malformed frames.
- Oversized frames.
- Slow consumers.
- Process restart.
- Truncated final WAL record.
- Invalid snapshot file.
- Missing or invalid manifest.

Strict recovery policy:

- Latest valid snapshot is loaded.
- WAL replay must be contiguous after snapshot sequence.
- A truncated final WAL record is allowed.
- Corruption in the middle of WAL is fatal unless explicit repair mode is added later.

## Extension Points

Stable extension points:

- Command registry.
- Eviction policy.
- Durability mode.
- Metrics sink.
- Future protocol adapters.

Avoid premature abstraction in:

- Storage internals.
- Allocator internals.
- Worker scheduling.
- WAL file format before first version stabilizes.

## Non-Goals for First Production Version

- Multi-node replication.
- Cluster membership.
- Cross-shard transactions.
- Pub/sub.
- Sorted sets.
- General-purpose memory allocator.
- Lock-free hash table.
- Exact global LRU/LFU.
- Windows/macOS support.

## Milestone 9 performance boundary

The benchmark controller is an outer-layer client of protocol, concurrency,
storage, memory, WAL, and snapshot APIs. It adds no benchmark shortcut to those
modules. Direct component results are labeled microbenchmarks. Embedded runs
include the production codec, bounded thread pool, and storage, while external
runs use TCP. Because the current production `RawByteSink` has no response path,
the embedded report explicitly excludes the epoll reactor and an external run
against that server fails rather than fabricating end-to-end results. See
[Milestone 9: Performance Engineering](milestone9_performance_engineering.md).
