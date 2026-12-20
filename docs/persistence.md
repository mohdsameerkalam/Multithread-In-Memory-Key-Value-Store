# Persistence

> Implementation status: Milestone 7 implements versioned full snapshots,
> atomic publication, background/manual creation, strict restore, TTL recovery,
> and snapshot-plus-WAL replay. See [the implemented snapshot design](milestone7_snapshot_persistence.md)
> and [the Milestone 6 WAL guarantees](milestone6_wal_crash_recovery.md).

## Purpose

This document specifies write-ahead logging, snapshots, manifest handling, recovery, durability modes, and persistence benchmarks.

See also:

- [Architecture](architecture.md)
- [Thread Model](thread_model.md)
- [Storage](storage.md)
- [Benchmarking](benchmarking.md)

## Persistence Goals

Persistence should provide:

- Crash recovery.
- Configurable durability.
- Bounded recovery time through snapshots.
- Strict corruption detection.
- Clear acknowledgment semantics.

Persistence should not attempt to provide replication or distributed consensus in the first production version.

## Durability Modes

### memory_only

No durability guarantee. Mutations are applied in memory and acknowledged immediately.

### wal_append

Mutation is acknowledged after the WAL record has been appended to the WAL file through the OS write path. This does not guarantee survival across power loss unless the OS and filesystem persist it.

### group_commit

Mutation is acknowledged after a batch containing the record is synced according to group commit policy.

This is the recommended default for durable benchmarking.

### always_fsync

Each mutation is acknowledged after an individual sync. This mode is primarily for testing and demonstrating durability/latency trade-offs.

## WAL Architecture

The first production version uses one global WAL writer.

Reasons:

- Total ordering of mutations.
- Simpler recovery.
- Simpler snapshot checkpoints.
- Easier future replication log.

Workers submit mutation records to the WAL writer. The WAL writer assigns sequence numbers.

```mermaid
sequenceDiagram
    participant W as Worker
    participant WAL as WAL Writer
    participant D as Disk
    participant S as Storage

    W->>WAL: Submit mutation record
    WAL->>WAL: Assign sequence number
    WAL->>D: Append batch
    alt durable mode requires sync
        WAL->>D: fsync/fdatasync
    end
    WAL-->>W: Completion
    W->>S: Apply mutation
    W-->>W: Build response
```

## WAL Record Format

Each WAL record must include:

```text
record_length
record_type
sequence_number
timestamp
worker_id
shard_id
opcode
payload
checksum
```

The checksum covers the record contents necessary to detect corruption.

The format must be versioned.

## WAL Segments

WAL files should be segmented:

```text
wal_000001.log
wal_000002.log
wal_000003.log
```

Segment metadata must allow recovery to find the correct replay order.

Segment rotation policy may be based on:

- Max segment size.
- Snapshot checkpoint.
- Manual administrative trigger.

## WAL Replay

Replay rules:

1. Read records in sequence order.
2. Validate checksums.
3. Apply records to storage.
4. Stop cleanly at a truncated final record.
5. Treat corruption before the final record as fatal.
6. Treat missing required segments as fatal.

Strict recovery is the default.

Repair mode may be added later but must be explicit.

## Snapshot Architecture

Snapshots bound recovery time.

A snapshot represents storage state at a checkpoint sequence number.

Recommended first implementation:

- Stop-the-world or short barrier snapshot.
- Correctness over low pause time.

Target architecture:

```mermaid
flowchart TD
    A[Snapshot requested] --> B[Ask WAL writer to flush through sequence N]
    B --> C[Workers enter snapshot barrier]
    C --> D[Serialize shard states]
    D --> E[Write snapshot.tmp]
    E --> F[Flush snapshot file]
    F --> G[Atomic rename to final snapshot]
    G --> H[Update manifest atomically]
    H --> I[Old WAL segments eligible for cleanup]
```

## Snapshot File Format

Snapshot files must include:

```text
snapshot_magic
format_version
checkpoint_sequence
created_at
shard_count
object_records
checksum
```

Each object record must include enough information to reconstruct:

- Key.
- Value.
- Version.
- Expiration timestamp.
- Flags needed for command semantics.

Eviction metadata may be rebuilt on load unless preserving it is explicitly required.

## Manifest

The manifest identifies the latest valid checkpoint.

Manifest data:

```text
format_version
latest_snapshot_path
latest_snapshot_sequence
wal_segment_start
created_at
checksum
```

Manifest updates must be atomic:

1. Write new manifest to temporary file.
2. Flush temporary file.
3. Rename into place.
4. Flush parent directory where practical.

## Recovery Workflow

```mermaid
flowchart TD
    A[Start server] --> B[Load manifest]
    B --> C{Valid snapshot?}
    C -->|Yes| D[Load snapshot]
    C -->|No| E[Start from empty state or fail by config]
    D --> F[Find WAL after checkpoint]
    E --> F
    F --> G[Replay contiguous WAL]
    G --> H[Rebuild expiration metadata]
    H --> I[Rebuild eviction metadata]
    I --> J[Start accepting traffic]
```

Recovery behavior must be configurable when no valid persistence state exists:

- Start empty.
- Fail startup.

For production-like mode, fail startup is safer.

## Expiration and Recovery

Recovered objects with expiration timestamps must be checked:

- If already expired at recovery time, they may be skipped or loaded and immediately expired.
- The chosen behavior must be documented and tested.

Recommended behavior: skip expired objects during recovery and count them in recovery metrics.

## Failure Cases

Required behavior:

- Truncated final WAL record: allowed.
- Corrupt middle WAL record: fatal.
- Missing WAL segment after snapshot checkpoint: fatal.
- Corrupt latest snapshot: fallback only if manifest or snapshot history supports previous snapshots; otherwise fatal.
- Manifest missing: configurable empty start or fatal.
- Manifest checksum failure: fatal unless explicit repair mode exists.

## Public Interfaces

Conceptual interfaces:

```text
WALWriter
  submit(record, durability)
  flush()
  sync()
  rotate()
  stop()

WALReader
  open_segments(path)
  read_next()

RecoveryManager
  recover()

SnapshotWriter
  create_snapshot(checkpoint_sequence)

SnapshotReader
  load(path)

Manifest
  load(path)
  update(metadata)
```

## Testing Requirements

Unit tests:

- WAL record serialization.
- Checksum validation.
- Sequence ordering.
- Truncated final record handling.
- Corrupt middle record handling.
- Snapshot serialization.
- Manifest update.

Integration tests:

- Write, stop, restart, verify.
- WAL-only recovery.
- Snapshot-plus-WAL recovery.
- TTL recovery.
- CAS version recovery.
- Delete recovery.
- Simulated crash during WAL append.
- Simulated crash during snapshot write.
- Simulated crash during manifest update.

## Metrics

Required metrics:

- WAL records appended.
- WAL bytes written.
- WAL append latency.
- WAL sync latency.
- Group commit batch size.
- Pending WAL bytes.
- WAL replay records/sec.
- WAL replay bytes/sec.
- Snapshot duration.
- Snapshot bytes written.
- Snapshot checkpoint sequence.
- Recovery duration.
- Recovered keys.
- Skipped expired keys.
- Corruption detection count.

## Benchmarks

Required persistence benchmarks:

- SET with persistence disabled.
- SET with WAL append.
- SET with group commit.
- SET with always sync.
- WAL replay throughput.
- Snapshot creation time.
- Recovery time with WAL only.
- Recovery time with snapshot plus WAL.
- Foreground latency impact during snapshot.

See [Benchmarking](benchmarking.md).

