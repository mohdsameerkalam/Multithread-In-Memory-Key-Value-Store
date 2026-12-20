# Storage

## Purpose

This document specifies the in-memory storage engine: key/value semantics, shard ownership, hash table design, object layout, memory management, TTL, atomic operations, batch behavior, and eviction.

The concurrent in-process implementation delivered for the requested Milestone
4 is documented in [Milestone 4: Concurrent Storage Engine](storage_milestone4.md).
The implemented concurrency and TTL subsystem is documented in
[Milestone 5: Concurrency and Expiration](milestone5_concurrency_expiration.md).
This document remains the source of truth for the longer-term worker-owned
storage, memory-engine, TTL, and eviction architecture.

See also:

- [Architecture](architecture.md)
- [Thread Model](thread_model.md)
- [Persistence](persistence.md)
- [Benchmarking](benchmarking.md)

## Storage Ownership

Storage is partitioned into shards. Shards are grouped and assigned to worker threads. A shard is mutated only by its owning worker.

This eliminates most storage locks and improves:

- Race avoidance.
- Cache locality.
- Tail latency.
- Maintainability.

## Key Model

Keys are byte strings.

The implementation must define:

- Maximum key size.
- Whether empty keys are allowed.
- Hash function.
- Binary-safe equality semantics.

Recommended first-version defaults:

- Binary-safe keys.
- Configurable maximum key size.
- Empty keys rejected unless explicitly supported.

## Value Model

Values are byte strings.

The storage engine does not interpret values except for numeric commands:

- `INCR`
- `DECR`

Numeric commands must validate that the stored value is a valid signed integer representation according to documented rules.

## Object Metadata

Each object has metadata:

```text
hash
key_size
value_size
version
expire_at_ms
flags
eviction_metadata
allocator_class
```

Metadata must support:

- Fast key comparison.
- CAS versioning.
- TTL checks.
- Eviction policy updates.
- Memory accounting.

## Hash Table

The storage engine uses a custom bucketized hash table rather than relying on `std::unordered_map`.

Goals:

- Cache-friendly lookup.
- Fewer heap allocations.
- Measurable probe behavior.
- Integration with object references.
- Control over resize behavior.

Bucket group concept:

```text
BucketGroup:
  fingerprints[fixed_count]
  object_refs[fixed_count]
```

Lookup path:

1. Compute hash.
2. Compute fingerprint/tag.
3. Locate initial bucket group.
4. Check fingerprints before touching object memory.
5. Compare full key only for matching fingerprints.

## Collision Handling

The implementation may use open addressing, bucket groups, or another documented strategy. It must expose:

- Load factor.
- Average probe length.
- P99 probe length.
- Resize count.
- Resize duration.

Synchronous resize is acceptable in early milestones. Incremental resize is preferred once the core system is stable.

## Object References

The hash table should store object references rather than owning high-level C++ containers. Object references may be pointers, offsets, or typed handles.

The chosen representation must define:

- Lifetime rules.
- Invalid reference behavior.
- Interaction with memory manager.
- Serialization implications.

## Memory Engine

The first production version uses a size-class memory engine, not a full general-purpose allocator.

Required features:

- Size classes.
- Free-list reuse.
- Object header pool.
- Key/value allocation.
- Large value fallback.
- Per-worker ownership where practical.
- Memory statistics.
- Fragmentation estimate.

Out of scope:

- Compaction.
- Object relocation.
- Fully lock-free allocation.

Required metrics:

- Active bytes.
- Allocated bytes.
- Resident bytes where available.
- Fragmentation ratio.
- Allocation latency.
- Free latency.
- Slab/size-class utilization.

## Command Semantics

### GET

Returns the value if the key exists and is not expired.

If the key is expired, lazy expiration removes it and returns not found.

### SET

Creates or replaces a value.

Must define whether `SET` clears existing TTL. Recommended first-version behavior: replacing a value clears TTL unless an explicit TTL option is included.

### DELETE

Deletes the key if present.

Returns whether the key existed.

### EXISTS

Returns true if the key exists and is not expired.

### EXPIRE

Sets an absolute or relative expiration deadline according to protocol semantics.

### TTL

Returns:

- Remaining time for expiring key.
- Sentinel for persistent key.
- Sentinel for missing key.

### INCR / DECR

Atomically modifies a numeric value on the owning worker.

### CAS

Compares object version to expected version. If equal, replaces value and increments version. If not equal, returns version mismatch.

### MGET

May span workers. Result order must match input key order.

`MGET` is not a transaction.

### MSET

Atomic only when all keys map to one shard group in the first production version.

Cross-shard atomic `MSET` must be rejected unless an explicit non-atomic mode is designed and documented.

## TTL and Expiration

Expiration is implemented with:

- Lazy expiration on access.
- Active expiration in worker maintenance cycles.

The expiration index must be shard-local.

Active expiration must be budgeted:

- Maximum keys scanned.
- Maximum time per cycle.
- Metrics for cleanup rate and drift.

Required metrics:

- Keys with TTL.
- Lazy expirations.
- Active expirations.
- Expiration drift P50/P95/P99.
- Active cycle duration.
- Expired memory retained estimate.

## Eviction

Milestone 8 implements global logical admission with these policies:

- No eviction.
- LRU.
- LFU with decay.

Storage is authoritative; policy metadata is advisory and candidates are
validated by copied key and object version.

Eviction behavior:

1. Detect memory pressure.
2. Prefer expired entries, then ask the selected policy.
3. Append victim erases and the incoming put as one WAL record.
4. Publish storage, accounting, policy state, and diagnostics.
5. Reject write if memory cannot be freed.

See [Milestone 8 memory management](milestone8_memory_management.md) for the
accounting formula, limit semantics, locking, recovery, and trade-offs.

Required metrics:

- Evicted keys.
- Evicted bytes.
- Eviction decision latency.
- Hit ratio.
- Miss ratio.
- Memory limit.
- Memory used.

## Public Interfaces

Conceptual interfaces:

```text
KVStore
  get(key)
  set(key, value, options)
  erase(key)
  exists(key)
  expire(key, deadline)
  ttl(key)
  incr(key, delta)
  cas(key, expected_version, value)
  mget(keys)
  mset(items)

HashTable
  find(key)
  insert(key, object_ref)
  erase(key)
  stats()

MemoryManager
  allocate(size)
  deallocate(allocation)
  stats()

ExpirationIndex
  set_deadline(object_ref, timestamp)
  clear_deadline(object_ref)
  run_cycle(budget)

EvictionPolicy
  on_access(object_ref)
  on_insert(object_ref)
  choose_victim(sample)
```

## Testing Requirements

Unit tests:

- All command semantics.
- Hash collisions.
- Resizing.
- Randomized storage operations.
- TTL edge cases.
- CAS version behavior.
- Memory allocation reuse.
- Eviction policy behavior.

Integration tests:

- Network command sequences.
- Concurrent client operations.
- Hot-key contention.
- TTL cleanup under load.
- Memory limit enforcement.
- Persistence interaction after WAL and snapshots are implemented.

## Benchmarks

Required storage benchmarks:

- GET latency.
- SET latency.
- DELETE latency.
- EXISTS latency.
- INCR latency.
- CAS success/failure latency.
- Hash table probe distribution.
- Memory overhead per key.
- Churn workload.
- Hot-key workload.
- Uniform and Zipfian workloads.

See [Benchmarking](benchmarking.md).

