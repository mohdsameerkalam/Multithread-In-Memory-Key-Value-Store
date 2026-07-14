# Milestone 4: Concurrent Storage Engine

## Scope

Milestone 4 adds the socket-independent `memkv_storage` library. It implements
`GET`, `SET`, `DELETE`, `EXISTS`, atomic `INCR`/`DECR`, version-based `CAS`,
`MGET`, and atomic single-shard `MSET`. The public entry point is
`memkv::storage::KVStore` in `include/memkv/storage/kv_store.hpp`.

This milestone does not connect storage to the protocol dispatcher because the
current wire format does not define CAS or storage response payloads. The
existing `ICommandDispatcher` boundary remains the integration point. TTL,
persistence, eviction, replication, snapshotting, and background work are not
implemented.

## Hash table and memory layout

A store owns a fixed vector of stable shard objects. Keys are mapped to shards
with a binary-safe 64-bit FNV-1a hash. Each shard owns a custom open-addressed
hash table rather than `std::unordered_map`.

The table is an array of bucket groups. Each group contains eight one-byte
control fingerprints followed by eight owned object references. A lookup scans
the compact control bytes first and dereferences an object only when its
fingerprint matches. Full hash and binary key equality then resolve fingerprint
collisions. Group-level linear probing handles collisions; tombstones preserve
probe chains after deletion. The group count is a power of two, so probe
wrapping uses a mask.

Objects hold the full hash, key, value, and version. Keys and values use
`std::string` as an owned contiguous byte container; embedded NUL bytes are
valid. Small-string optimization avoids separate allocation for short data.
One object allocation per entry is an intentional intermediate trade-off until
the architecture's size-class memory-engine milestone supplies object handles.
No pointer or view into an object escapes the module.

The table grows synchronously at a 70% maximum occupied load. Resize allocates
a replacement group array before moving any owned object references, so an
allocation failure leaves the original table unchanged. Tombstone-heavy tables
are rebuilt at their current capacity.

## Synchronization strategy

The default store has 64 independent shards. Each shard has its own
`std::shared_mutex`:

- `GET`, `EXISTS`, MGET shard slices, `size`, and statistics use shared locks.
- `SET`, `DELETE`, `INCR`, `DECR`, `CAS`, and `MSET` use an exclusive lock only
  for the target shard.
- No operation acquires two shard locks at once.
- Lock ownership is RAII-managed.

This permits readers on the same shard to proceed together and operations on
different shards to proceed independently. It avoids the serialization and
cache-line movement of one global mutex. The fixed shard count also avoids
unsafe lock relocation while the store is live.

The long-term thread model routes mutations to worker-owned shard groups. A
thread-safe storage boundary is still useful in this milestone for direct
in-process use and testing; later worker ownership can remove most actual lock
contention without changing `KVStore` command semantics. IO and protocol code
do not access table internals.

Lock contention counters increment only when a non-blocking lock probe fails
and the operation must wait. The benchmark reports shared and exclusive counts.
They are diagnostic event counts, not wait duration.

## Command semantics

Keys must be non-empty. Values may be empty and both are binary-safe.
Recoverable validation errors use `Result<T>` and stable `ErrorCode` values.
Allocation and standard synchronization failures may propagate exceptions; the
store remains valid.

- `GET` returns an owned optional value/version record.
- `SET` inserts or replaces and returns the assigned version.
- `DELETE` and `EXISTS` return booleans.
- `INCR` and `DECR` treat a missing key as numeric zero, use a strict signed
  decimal representation, store canonical decimal text, and reject invalid
  values or signed 64-bit overflow without mutation. A negative delta is valid.
- `CAS` updates only when the expected version matches. Missing and mismatch
  outcomes are ordinary results; mismatch returns the current version.
- Versions are monotonically allocated per shard for every successful mutation,
  including deletion. Delete/recreate therefore does not re-use an old version
  and avoids a key-level ABA match during process lifetime.
- `MGET` preserves input order and duplicate keys. It groups lookups by shard,
  but it is not a globally consistent point-in-time snapshot.
- `MSET` requires at least one unique, non-empty key and follows the architecture
  rule that every item must map to one shard. Cross-shard atomic batches are
  rejected rather than taking nested locks. A future batch coordinator can
  route or reject them before storage.

## Exception safety and atomicity

Read operations copy their result while holding the shared lock. If copying
throws, storage is unchanged.

Single-key writes prepare owned keys and values before publishing them. Table
growth completes before insertion. Existing values are committed with
non-throwing swaps.

`MSET` validates the complete batch, computes hashes, allocates every prospective
object, allocates its result array, checks version capacity, and reserves table
capacity before changing an entry. After mutation starts, only non-throwing
moves, swaps, integer assignments, and pointer publication remain. It therefore
has all-or-nothing behavior for validation and allocation failures.

Each single-key operation is linearizable at the acquisition of its target
shard lock. Atomic numeric and CAS operations perform read/validate/write under
one exclusive lock. Moving, assigning, or destroying a store is not safe while
operations are in flight and requires lifecycle coordination by the owner.

## Complexity

Let `n` be stored keys, `s` shards, `b` batch items, and `p` the probe length.
With a controlled load factor, expected `p` is constant.

| Operation | Expected time | Additional memory |
|---|---:|---:|
| GET / EXISTS | O(1) | O(value bytes) for GET result |
| SET / DELETE | O(1), O(n/s) on resize | O(key + value) for insert |
| INCR / DECR / CAS | O(1) | O(new value bytes) |
| MGET | O(b) | O(b + returned value bytes) |
| single-shard MSET | O(b), plus resize | O(b + input bytes) staging |
| size / stats | O(s), plus O(n) for detailed memory stats | O(1) |

Worst-case adversarial collisions make lookup and mutation O(n/s). FNV-1a is
stable and inexpensive but is not collision-resistant against hostile keys;
keyed hashing is a future hardening option if the threat model requires it.

## Cache locality and trade-offs

Fingerprint arrays keep the common negative-lookup path compact and avoid
loading keys for most candidates. Stable shard allocations isolate mutex cache
lines (`Shard` is cache-line aligned) and prevent a shard table from moving.
Independent tables reduce cross-thread cache-line bouncing.

Compared with `std::unordered_map` plus one mutex, this design provides parallel
shards, concurrent readers, compact probe metadata, controlled load/resize
behavior, stable hashing, version storage, and measurable contention. Costs are
more implementation complexity, synchronous per-shard resize pauses, one object
allocation per entry, a fixed shard count, and no protection against deliberate
hash-flooding. A global mutex implementation would be shorter and easier to
prove but would serialize unrelated keys and every reader behind writes.

## Failure modes and limits

- Invalid options throw `std::invalid_argument` during construction.
- Empty keys, empty/duplicate MSET batches, and cross-shard MSET return
  `invalid_argument`.
- Non-numeric values return `invalid_value`.
- Numeric or version exhaustion returns `overflow` without partial mutation.
- Allocation failure propagates `std::bad_alloc`; published state remains valid.
- Synchronous resize pauses only writers/readers targeting that shard.
- Reader starvation behavior follows the platform `std::shared_mutex`
  implementation; no fairness guarantee is added by C++20.
- Statistics are a sequential collection across shards, not one global snapshot.

TTL, memory limits, eviction, durability, and crash recovery are deliberately
absent, so process exit loses all data and memory can grow until allocation
fails.

## Tests and race detection

The `unit.storage` target covers every command, binary data, large values,
invalid input, overflow, CAS versions, batch ordering, resizing, concurrent
readers, concurrent writers, mixed workloads, and hot-key atomicity.
`stress.storage` covers 50,000 keys, a 100,000-operation reference-model test,
and 400,000 concurrent randomized increments. The random seed is printed.

Run normal tests:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Run the storage tests alone:

```bash
ctest --test-dir build -R 'unit.storage|stress.storage' --output-on-failure
```

Build and run with ThreadSanitizer on a supported Linux GCC/Clang toolchain:

```bash
cmake -S . -B build-tsan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DMEMKV_ENABLE_TSAN=ON
cmake --build build-tsan --parallel
ctest --test-dir build-tsan -R 'unit.storage|stress.storage' --output-on-failure
```

A clean ThreadSanitizer run is the race-detection acceptance check.

## Benchmark harness

Build in Release mode, then list workloads:

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel
./build-release/memkv_storage_benchmark --list
```

Example invocations:

```bash
./build-release/memkv_storage_benchmark --workload get \
  --threads 8 --operations 2000000 --warmup 200000 \
  --keys 100000 --value-size 64 --shards 64

./build-release/memkv_storage_benchmark --workload set \
  --threads 8 --operations 2000000 --warmup 200000 \
  --keys 100000 --value-size 256 --shards 64

./build-release/memkv_storage_benchmark --workload mixed \
  --threads 8 --operations 2000000 --warmup 200000 \
  --keys 100000 --value-size 256 --shards 64 --read-percent 80
```

For concurrent scaling, run the same `scaling` workload with `--threads 1`, `2`,
`4`, `8`, and the desired machine-specific maximum while keeping all other
arguments fixed.

The executable emits one measured JSON result containing requests/second,
P50/P95/P99 operation latency, engine-estimated memory, error count, and shared
and exclusive lock-contention events. Latency instrumentation records every
operation and is therefore part of the measured harness overhead. Memory is an
engine allocation estimate, not process RSS. No performance result is checked
in or claimed by this milestone.
