# Milestone 7: Snapshot Persistence

## Scope and guarantees

Milestone 7 adds full database snapshots on top of the Milestone 6 ordered WAL.
It includes a versioned binary format, strict reader, atomic publisher,
condition-variable-driven worker, manual and periodic triggers, snapshot-plus-WAL
startup recovery, TTL reconstruction, graceful-shutdown snapshots, fault
injection, correctness tests, and measured benchmark scenarios. Replication,
distributed checkpoints, eviction, a metrics framework, and WAL shipping remain
out of scope.

`KVStore` remains authoritative while the process runs. A snapshot is an owned,
immutable copy used only for persistence and recovery. It never becomes a second
live storage engine.

## Point-in-time consistency and locking

`KVStore::capture_snapshot` acquires shared locks for every shard in ascending
shard order. Existing readers continue; writers, deletes, TTL changes, and
expiration cleanup wait. Once all locks are held, the capture reads the WAL
manager's latest appended sequence and copies every logically live key, value,
version, and absolute Unix expiration timestamp. Expired objects still awaiting
physical cleanup are omitted. All locks are released before file encoding,
validation, synchronization, or rename.

This is a strict logical point-in-time view: no mutation can append or publish
between the recovery-position read and the object copies. The Milestone 6 rule
that a shard lock spans WAL append completion and in-memory publication is
essential. Acquiring all shard locks waits for every in-flight mutation to
finish, and the WAL writer never acquires a shard lock, so no lock cycle exists.

The foreground pause is the in-memory copy, not disk time. Its duration is O(n)
in live records. Peak incremental memory is approximately all live key/value
bytes plus one `SnapshotRecord` per key, temporary key copies used by strict
validation, and a 64 KiB validation buffer. This deliberate short-barrier design
is simpler than versioned entries or copy-on-write and is measured by the
snapshot benchmark.

Lock order is:

1. Capture acquires shard shared locks from shard 0 upward.
2. Mutation code holds only one shard exclusive lock while calling the WAL.
3. The WAL thread never calls storage.
4. The expiration scheduler never holds its wheel mutex while acquiring a shard.
5. The snapshot worker releases all shards before `WALManager::flush` and disk IO.

## Binary format version 1

Every integer is fixed-width and little-endian. Signed timestamps are encoded as
their two's-complement 64-bit bit pattern. Files are built field-by-field; native
objects, padding, pointers, mutexes, iterators, and container internals are never
written. Readers assemble integers byte-by-byte and perform no unaligned casts.

### File header (64 bytes)

| Offset | Size | Type | Field |
|---:|---:|---|---|
| 0 | 8 | bytes | magic `MKVSNAP\0` |
| 8 | 2 | `uint16` | format version, currently 1 |
| 10 | 2 | `uint16` | header size, 64 |
| 12 | 4 | `uint32` | flags, must be zero |
| 16 | 8 | `int64` | creation time, Unix milliseconds |
| 24 | 8 | `uint64` | record count |
| 32 | 8 | `uint64` | last included WAL sequence |
| 40 | 8 | `uint64` | payload bytes |
| 48 | 4 | `uint32` | CRC-32 of the complete payload |
| 52 | 4 | `uint32` | CRC-32 of header bytes 0 through 51 |
| 56 | 8 | `uint64` | reserved, must be zero |

A non-empty snapshot must carry a nonzero WAL sequence. Sequence zero is valid
only for an empty database with no committed mutation history.
The CRC uses the IEEE reflected polynomial `0xEDB88320`, initial state
`0xFFFFFFFF`, and final complement. Header and payload checksums are separate so
metadata damage is diagnosed before any allocation based on that metadata.

### Record header (32 bytes), then payload

| Offset | Size | Type | Field |
|---:|---:|---|---|
| 0 | 4 | `uint32` | key length |
| 4 | 4 | `uint32` | value length |
| 8 | 8 | `int64` | absolute expiration Unix ms, or -1 |
| 16 | 8 | `uint64` | object version, nonzero |
| 24 | 2 | `uint16` | flags; bit 0 means expiration present |
| 26 | 2 | `uint16` | reserved, must be zero |
| 28 | 4 | `uint32` | full record bytes including this header |
| 32 | key length | bytes | binary key |
| next | value length | bytes | binary value |

An empty value is valid; an empty key is not. If the expiration flag is clear,
the timestamp must be -1. If set, it must be positive. Unknown flags are
rejected. The reader checks the configured file, key, and value limits before
constructing strings. Addition is performed in widened 64-bit values and is
checked against remaining payload bytes and the configured maximum before use.

The version field is part of command semantics and restores each shard's next
version allocator. Record order is not semantically significant and must not be
treated as hash-table iteration order. Duplicate keys are rejected.

## Atomic publication

`SnapshotWriter` performs:

1. Validate options and the complete captured view without opening a file.
2. Remove only the configured stale temporary path.
3. Create that path with `O_CREAT | O_EXCL`.
4. Write a placeholder header and stream record headers, keys, and values.
5. Rewrite the completed header at offset zero.
6. Because raw `write` has no C++ userspace stream buffer, no `fflush` is needed.
7. `fdatasync` the completed temporary file.
8. Reopen and strictly validate the entire temporary snapshot.
9. Atomically `rename` it over the configured active path.
10. `fsync` the common parent directory.

The active file is never opened for writing. Every failure before rename removes
the temporary file through RAII and leaves the previous active snapshot intact.
A failure after rename, such as directory-sync failure, is reported as failure;
the new active file is already complete and validated but rename durability is
uncertain across sudden power loss. Startup ignores and removes only the exact
configured temporary path.

Active and temporary paths must share a parent directory so rename has
same-filesystem atomic semantics. One active generation is supported. The
configured retained count must therefore be 1; no valid active snapshot is
deleted as cleanup.

## WAL coordination and mutation ordering

The precise normal ordering is:

```mermaid
sequenceDiagram
    participant C as Command thread
    participant S as Storage shard
    participant W as WAL writer
    participant P as Snapshot worker
    participant D as Disk

    C->>S: acquire shard exclusive lock
    S->>W: append final-state mutation
    W->>D: write record; sync per configured policy
    W-->>S: append completion with monotonic sequence
    S->>S: publish value/version/TTL
    S-->>C: release shard lock and return
    P->>S: acquire every shard shared lock
    P->>W: read last appended sequence N
    P->>P: copy complete logical state
    P->>S: release every shard lock
    P->>W: flush through at least N
    W->>D: fdatasync WAL
    P->>D: write, sync, and validate temporary snapshot
    P->>D: atomic rename and directory fsync
    Note over P,W: WAL retention is unchanged in Milestone 7
```

The snapshot cannot claim a sequence whose mutation is absent: all mutations
are excluded during the checkpoint read, and an in-flight mutation holds its
exclusive shard lock until both WAL completion and storage publication finish.
The post-capture WAL flush preserves the configured guarantee and ensures WAL is
durable through the recorded recovery position before publication.

Milestone 7 deliberately retains every WAL segment. No segment is truncated or
deleted, so required recovery data cannot be lost during cleanup. Segment
reclamation at snapshot boundaries remains a future retention optimization; it
must first teach the WAL scanner to begin from a retained checkpoint segment.
## Startup recovery

`PersistentStore::open` completes recovery before returning a store to its
caller:

1. Validate snapshot configuration.
2. Remove an interrupted temporary file.
3. If no active snapshot exists, start with an empty store and replay all WAL.
4. If an active snapshot exists, validate magic, version, header CRC, counts,
   lengths, flags, timestamps, payload CRC, duplicates, and exact EOF.
5. Restore valid records without a mutation sink. Already expired records are
   skipped, but their versions still advance the shard allocator.
6. Replay only WAL records with sequence greater than the snapshot sequence.
7. Still parse and validate older WAL records, segment continuity, and checksums.
8. Require the available WAL last sequence to be at least the snapshot sequence.
9. Open the WAL writer, install it as mutation sink, then start the snapshot
   worker. Only then does `open` return.

Snapshot restore calls the storage import seam and never emits WAL. Future
absolute expirations are converted to representable steady-clock deadlines and
rescheduled in the expiration subsystem. Invalid or unrepresentable timestamps
fail recovery. TTL is never recomputed from its original duration, so restart
cannot extend a key's life.

```mermaid
flowchart TD
    A[PersistentStore open] --> B[Validate config and remove state.tmp]
    B --> C{state.snap exists?}
    C -->|No| F[Empty KVStore]
    C -->|Yes| D[Strict header record and CRC validation]
    D -->|Invalid| X[Fail startup]
    D -->|Valid| E[Restore live records and TTL schedule]
    E --> G[Checkpoint N]
    F --> G0[Checkpoint 0]
    G --> H[Scan complete WAL and apply sequence greater than N]
    G0 --> H
    H -->|Gap corruption or WAL behind N| X
    H --> I[Open WAL writer]
    I --> J[Install mutation sink]
    J --> K[Start snapshot worker]
    K --> L[Persistence store available]
```

Recovery behavior is strict:

- Missing snapshot: WAL-only recovery.
- Valid snapshot: restore then WAL tail replay.
- Empty, truncated, corrupt, unsupported, or trailing-garbage snapshot: fail.
- Missing WAL with snapshot sequence zero: valid snapshot-only empty-history case.
- Missing/short WAL with a positive snapshot sequence: fail metadata agreement.
- WAL containing only included records: validate them and replay none.
- WAL containing newer records: replay exactly the newer contiguous suffix.
- Corrupt final WAL tail: retain Milestone 6 repair behavior, provided the valid
  prefix still reaches the snapshot sequence.

## Worker and manual trigger

`SnapshotManager` owns one `std::jthread`. It waits on a condition variable until
the periodic deadline, an explicit trigger, or shutdown. A zero interval disables
automatic work. Manual `trigger_snapshot` wakes the worker and waits for the
attempt's result. Calls that overlap an active/pending generation share or queue
work through the one worker; serialization never overlaps.

An attempt records running state, count, duration, published bytes, metadata,
and the last error. Failures are returned to manual callers and retained in
status but do not terminate the server or the worker. All thread entry points
catch exceptions.

Shutdown policy is wait, not cancellation: an active file operation is allowed
to finish because aborting an arbitrary write cannot make it safer. If configured,
shutdown waits for any older generation and then requests a distinct final
snapshot generation. It next requests stop, joins the worker, destroys storage
(draining expiration callbacks while WAL remains live), and
finally flushes/closes the WAL. Repeated close calls are safe.

```mermaid
sequenceDiagram
    participant O as Lifecycle owner
    participant P as Snapshot worker
    participant W as WAL
    participant S as Storage

    O->>O: stop accepting new requests
    alt snapshot_on_shutdown
        O->>P: trigger and wait
        P->>S: capture point-in-time view
        P->>W: flush checkpoint
        P-->>O: publication result
    end
    O->>P: request stop
    O->>P: join
    O->>S: destroy; drain expiration callbacks
    O->>W: flush close and join
```

## Crash cases

```mermaid
flowchart TD
    A[Begin snapshot] --> B[Write state.tmp]
    B --> C{Crash before rename?}
    C -->|Yes| D[Old state.snap remains active]
    D --> E[Startup removes state.tmp]
    C -->|No| F[Validate and rename state.tmp to state.snap]
    F --> G{Crash before directory fsync or future WAL cleanup?}
    G -->|Yes| H[Filesystem exposes old or complete new snapshot; WAL retained]
    G -->|No| I[New snapshot durably published]
    H --> J[Strict validation plus full WAL makes recovery safe]
    I --> J
```

There is no WAL deletion in this milestone. The manager still crosses a tested
post-publication retention hook, but failures before, during, or after that
boundary retain the complete WAL. This consumes more disk but is the safe policy
until checkpoint-aware segment deletion is implemented.

## Configuration

| Key / option | Default | Rule |
|---|---:|---|
| `snapshot_enabled` | `false` | Explicitly enables manager and restore path |
| `snapshot_file_path` | `snapshot.bin` | Active file; non-empty filename |
| `snapshot_temporary_path` | `snapshot.tmp` | Distinct file in same parent |
| `snapshot_interval_ms` | `300000` | Zero disables periodic snapshots |
| `snapshot_on_shutdown` | `true` | Final snapshot during graceful close |
| `maximum_snapshot_bytes` | 1 GiB | At least the 64-byte header |
| `maximum_snapshot_key_bytes` | 1 MiB | Positive and no larger than file limit |
| `maximum_snapshot_value_bytes` | 16 MiB | Positive and no larger than file limit |
| `snapshot_validation_mode` | `strict` | `checksum` or `strict`; both enforce structural safety and CRC |
| `retained_snapshot_count` | `1` | Only one active generation is supported |

The process `Config` parser validates these keys. Persistence callers also pass
the corresponding typed `SnapshotOptions`; it is independently validated at
startup so library use cannot bypass limits. Relative paths are resolved by the
process working directory. Tests never rely on hard-coded production paths.

## Fault handling and validation

The test-only callback can fail temporary cleanup/create, header/record write,
userspace flush boundary, file sync, validation, rename, directory sync, WAL
retention, restore, and worker startup. Production leaves it empty. Writer errors include
the operation and operating-system message. Short writes are retried; a zero or
failed write is never treated as completion.

Reader validation is hostile-input validation. It checks the maximum file size
before reading, validates the fixed header before using counts, ensures the
declared payload exactly matches file size, bounds record count by minimum record
size, validates key/value lengths before allocation, checks record-size addition
in widened arithmetic, rejects duplicate keys and invalid TTL metadata, streams
checksum validation, and requires exact EOF.

## Tests and benchmarks

`unit.snapshot` covers empty/full snapshots, binary keys and values, empty and
large values, overwrite/delete semantics, exact versions, live/expired TTLs,
metadata and checksum, snapshot plus WAL tail, included-WAL suppression,
corruption, invalid magic/version, truncation, trailing garbage, the complete
pre-publication fault matrix, interrupted temporary files, writes and reads
during blocked disk serialization, simultaneous requests, repeated close,
automatic intervals, a distinct final snapshot after in-flight work, startup
faults, WAL metadata disagreement, post-rename sync, and WAL-retention failure.

`memkv_snapshot_benchmark` provides measured `snapshot_time`, `restore_time`,
and `runtime_impact` workloads. Dataset size, value size, TTL percentage, WAL
tail size, and operation count are configurable. Output distinguishes wall-clock
snapshot/restore time, total wall and process CPU time, process CPU utilization,
the measured all-shard capture-lock hold time, before/during/after throughput,
during-snapshot P50/P95/P99 request latency, bytes, estimated capture memory,
snapshot records restored, WAL records replayed, compiler/build metadata,
kernel, CPU concurrency, and error count. Setup/population is outside measured
snapshot and restore intervals. No measured result is committed or claimed.

## Known limitations

- One snapshot generation is retained; there is no fallback history or manifest.
- Strict mode fails startup on an invalid active snapshot instead of silently
  falling back to empty state.
- All shard writers pause during the O(n) memory-copy phase. Disk serialization
  is fully concurrent with requests.
- WAL segments are retained indefinitely; safe reclamation is future work.
- The raw networking executable is still not wired to the storage command
  dispatcher, matching the Milestone 6 persistence-library integration boundary.
