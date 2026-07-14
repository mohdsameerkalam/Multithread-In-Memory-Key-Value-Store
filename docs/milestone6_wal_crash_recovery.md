# Milestone 6: Write-Ahead Logging and Crash Recovery

## Scope

Milestone 6 adds a production-inspired, WAL-only persistence path:

- one ordered WAL manager and writer thread;
- a versioned binary record and segmented log format;
- bounded producer buffering and configurable sync policies;
- startup replay with exact value, version, delete, batch, and TTL restoration;
- segment rotation, checksums, partial-write handling, and corruption detection;
- graceful storage-before-WAL shutdown;
- deterministic failure tests and measured benchmark scaffolding.

Snapshotting, manifests, replication, and eviction are deliberately absent.
`PersistentStore` owns the WAL-only startup and shutdown sequence. The
`KVStore::restore` import seam is intentionally usable by a future snapshot
loader, so snapshotting will not require changing public storage or WAL APIs.

## Write-ahead invariant and ownership

`KVStore` remains the source of truth. A `MutationSink` is installed only after
startup recovery. Each mutating operation does all validation, allocation, and
capacity preparation while holding its target shard's exclusive lock. It then
writes the final-state mutation to the sink and publishes only after that call
succeeds. A WAL error is returned to the caller and leaves visible storage
unchanged.

The shard lock stays held across the WAL completion. This guarantees that WAL
sequence order and publication order agree for every shard, while unrelated
shards can prepare work concurrently. The WAL has one bounded MPSC submission
queue and one file-owning writer thread. Producers block when the configured
pending-byte limit is reached; memory cannot grow without bound.

The WAL stores final state rather than command intent. A put carries the exact
version and absolute Unix expiration time; an erase carries the consumed
version. `INCR`, `DECR`, `CAS`, `EXPIRE`, active/lazy expiration, and atomic
single-shard `MSET` therefore recover without re-running timing-sensitive or
conditional command logic. One MSET is one WAL record containing multiple
mutations.

## Binary formats

All integers are fixed-width little-endian values. Native structs and padding
are never written. CRC-32 (IEEE polynomial) checks both segment metadata and
each complete record.

Segment header (32 bytes):

| Offset | Size | Field |
|---:|---:|---|
| 0 | 8 | `MKWALSEG` magic |
| 8 | 2 | format version (`1`) |
| 10 | 2 | header size (`32`) |
| 12 | 8 | segment ID |
| 20 | 8 | first sequence expected in this segment |
| 28 | 4 | CRC-32 of bytes 0–27 |

Record header (48 bytes), payload, then a four-byte CRC:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `MKWL` record magic |
| 4 | 2 | format version (`1`) |
| 6 | 2 | header size (`48`) |
| 8 | 4 | total record length including CRC |
| 12 | 1 | record type (`1`, mutation batch) |
| 13 | 1 | flags |
| 14 | 2 | reserved |
| 16 | 8 | global sequence number |
| 24 | 8 | Unix timestamp in milliseconds |
| 32 | 4 | worker ID (currently zero) |
| 36 | 4 | storage shard ID |
| 40 | 4 | mutation count |
| 44 | 4 | payload byte count |

Each mutation payload starts with a 28-byte header: kind, flags, reserved,
key/value lengths, object version, and absolute expiration milliseconds. Key
and value bytes follow without encoding and remain binary-safe. Erases must not
contain a value or expiration. Lengths, kinds, flags, counts, sequence numbers,
segment IDs, shard IDs, checksums, and configured size limits are validated
during replay.

Segments are named `wal_00000000000000000001.log` and rotate before a record
would exceed `maximum_segment_bytes`. A record is never split. Segment IDs and
record sequences must be contiguous. Manual `rotate()` is also supported.

## Flush policies and guarantees

An append returns only after the writer has issued the complete record to the
kernel. The policies decide when `fdatasync` establishes power-loss durability:

- `Always`: sync every record before its mutating command returns. This has the
  strongest guarantee and the highest syscall/storage latency.
- `Every N operations`: sync when the unsynced count reaches N. Appends before
  the boundary may return after the kernel write, enabling group commit and
  higher throughput.
- `Every T milliseconds`: sync on a writer-thread deadline even when no new
  operation arrives. It bounds the normal unsynced time window.

For all policies, records whose append returned survive ordinary process
termination because they have left process-owned buffers. Only `Always` also
guarantees those acknowledgements after sudden power loss, subject to the
filesystem, kernel, and storage device honoring `fdatasync`. The N/T policies
may lose the most recently acknowledged, not-yet-synced operations during
power or kernel failure. `flush()` and graceful `close()` drain the queue and
sync through the latest assigned sequence.

The writer queue coalesces concurrently submitted work into bounded batches,
reducing scheduling and wakeup overhead. `Always` intentionally retains an
individual sync boundary. The maximum pending and batch byte settings bound
memory and latency; oversized records are rejected before enqueue.

## Recovery algorithm

`PersistentStore::open` performs these steps before exposing storage:

1. Create an empty `KVStore` without a mutation sink.
2. Discover numerically named WAL segments and require contiguous IDs.
3. Validate each segment header and its expected first sequence.
4. Parse records in order, checking structural bounds, CRC, payload rules, and
   contiguous global sequence numbers.
5. Apply each final-state batch through `KVStore::restore`, bypassing the WAL.
   Recorded object versions and shard version allocators are restored exactly.
6. Convert future Unix expiration deadlines back to steady-clock deadlines,
   reschedule them, and skip already expired values.
7. Open the WAL manager, truncate an invalid final tail to its last valid byte,
   create a new segment, and install it as the store's mutation sink.

Replay stops at the last valid record for a short final header/body or a
checksum-corrupted final record. The recovery report distinguishes partial and
corrupted tails. Corruption before the final record, corruption in a non-final
segment, sequence gaps, missing segments, invalid headers, malformed payloads,
and shard mismatches fail startup. There is no implicit repair mode for middle
corruption.

## Failure modes

- WAL open/write/sync/rotation failure: the manager enters a terminal error
  state, wakes queued producers, and rejects subsequent mutations.
  If a write syscall reports failure after writing a complete prefix, those
  records may replay even though their callers received an error; this is an
  indeterminate commit and requires stopping/recovering the terminal manager.
- Queue pressure: producers wait; pending bytes remain bounded.
- Oversized record: rejected without storage mutation.
- Unexpected process death during append: a complete record replays; an
  incomplete final record is ignored.
- Corrupted final record: reported and excluded; the valid prefix replays.
- Corruption before the tail: startup fails with `io_error`.
- Expiration scheduler failure during recovery: startup fails.
- Allocation failure during recovery: startup fails before the store is exposed.

Clean shutdown destroys the store first, draining expiration callbacks while
the WAL remains available, then drains/syncs/stops the writer and closes the
segment descriptor.

## Tests

`unit.persistence` covers WAL writes, exact restart recovery, deletes, numeric
operations, TTL reconstruction, all flush policies, automatic rotation,
partial tails, corrupted tails, fatal middle corruption, a `fork`/`_exit`
process-crash simulation, large replay, and concurrent shard writes. Existing
storage, expiration, protocol, network, and stress suites remain regression
coverage.

## Benchmark harness

`memkv_wal_benchmark` exposes measured scaffolding for:

- `wal_write_throughput`
- `recovery_speed`
- `flush_latency`
- `replay_throughput`

Example:

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel
./build-release/memkv_wal_benchmark --list
./build-release/memkv_wal_benchmark \
  --workload wal_write_throughput --operations 1000000 \
  --value-size 256 --flush-every 64
```

The executable emits JSON containing configuration, measured write rate,
recovery time, replay rate, average measured sync latency, bytes, records, and
errors. No benchmark number is claimed or checked into the repository.
