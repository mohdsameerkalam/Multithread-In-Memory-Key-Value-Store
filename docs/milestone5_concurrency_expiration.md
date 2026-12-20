# Milestone 5: Concurrency and Expiration

## Scope

Milestone 5 adds reusable concurrency primitives and TTL expiration:

- A fixed-size worker pool and bounded MPMC task queue.
- A condition-variable-driven background scheduler.
- A single-level hashed timing wheel with rotation counters.
- KVStore::expire, KVStore::ttl, and SET with a relative TTL.
- Lazy expiration on access and active expiration in background workers.
- Expiration, utilization, scheduler latency, and queue latency metrics.

Persistence, eviction, networking/storage wiring, replication, and later
milestones were out of scope. The protocol recognized EXPIRE as opcode 0x19;
at this milestone boundary, the socket dispatcher still returned Not Implemented.
The current production adapter now defines and executes those response payloads.

## Timer wheel design

HashedTimerWheel uses a configurable tick duration and fixed array of slots:

    slot = deadline_tick % slot_count
    rotations = (deadline_tick - current_tick - 1) / slot_count

Each slot is a chunked deque. On a tick, the scheduler visits only that slot.
Entries with remaining rotations are decremented; entries at zero are due.
Rounding up ensures active deletion never occurs before a deadline.

Scheduling is amortized O(1), and advancing one tick is O(k), where k is the
number of entries in the current slot. Storage access remains average O(1).
The structure uses O(n + s) memory for n timers and s slots. There is no
database scan, and an empty wheel advances across idle time in O(1).

The default 10 ms tick and 4096 slots give a roughly 40-second direct horizon.
Longer TTLs remain in the same slot with a rotation counter. A smaller tick
lowers quantization at the cost of more scheduler wakeups.

### Why a timing wheel

Millions of TTL keys make per-timer O(log n) priority-queue insertion and
removal expensive and concentrate scheduling mutations on one heap. A hashed
wheel provides constant-time insertion, stable bucket storage, and natural
batching for expiration storms.

Compared with a binary heap priority queue:

- The wheel has amortized O(1) insertion versus O(log n).
- It processes one bucket per tick instead of repeatedly touching a global root.
- It naturally batches equal and nearby deadlines.
- A heap gives exact next-deadline ordering. The wheel trades exactness for
  bounded tick quantization and periodic condition-variable deadlines.
- A wheel can accumulate an uneven bucket. The bounded worker queue applies
  back-pressure instead of allowing an expiration storm to create unbounded
  runnable work.

Cancellation does not search or unlink a timer. Updating a TTL, overwriting a
key, or deleting a key leaves the old entry in place. Each entry carries the
key, absolute deadline, and shard-generated expiration generation. When it
fires, storage compares all three under the shard lock. Stale entries become
cheap no-ops. This preserves O(1) updates and avoids cross-thread timer handles.

## Thread model and ownership

    Command thread -- SET / EXPIRE --> KVStore shard
           |                              ^
           +--> timing wheel --> queue --> expiration workers

The storage engine remains the only owner of stored objects and the only
component that deletes them. The expiration subsystem owns timer metadata and
coordinates when cleanup should be attempted. Background callbacks invoke a
conditional storage operation; they never retain object pointers or mutate a
bucket table directly.

Runtime threads:

- Caller threads execute commands and lazy expiration.
- One scheduler/cleanup thread owns timing-wheel advancement. It waits with a
  condition variable and wait_until; there is no polling sleep loop.
- A fixed number of expiration workers execute due callbacks.

The scheduler removes due entries while holding its mutex, releases the mutex,
then submits callbacks to the pool. If the bounded queue is full, submission
blocks and propagates back-pressure to the scheduler. This bounds runnable
memory and deliberately lets scheduler latency expose overload.

Shutdown order is scheduler first, worker pool second, shards last. The
scheduler stops accepting timers and joins. The pool closes its queue, drains
accepted work, catches task exceptions, and joins every worker. Shards remain
alive until all callbacks complete.

## Synchronization strategy

Each storage shard retains its shared mutex:

- Normal non-expired reads use a shared lock.
- SET, DELETE, EXPIRE, numeric writes, CAS, and expiration use the exclusive
  shard lock.
- A read that observes an expired object captures generation and deadline,
  releases the shared lock, then requests conditional deletion.

No operation holds the scheduler mutex while acquiring a shard lock. Scheduling
may occur while a shard lock is held, but scheduler insertion never calls
storage. Workers acquire shard locks only after the wheel mutex is released.
This one-way ordering prevents a lock cycle.

Expiration generations are allocated per shard. Generation plus deadline
validation prevents:

- An old TTL deleting a persistent overwrite.
- The first of two EXPIRE calls deleting at the superseded deadline.
- Delete/recreate ABA races.
- Active cleanup racing with lazy cleanup.

Metrics use relaxed atomics because they are diagnostic. Queue and lifecycle
transitions use mutexes, condition variables, and acquire/release state.

## Command semantics

- SET without TTL clears an existing TTL.
- SET with TTL requires a positive relative duration.
- EXPIRE on a missing or already expired key returns false.
- EXPIRE with a non-positive duration deletes an existing key immediately.
- TTL returns missing, persistent, or expiring with a positive millisecond
  duration rounded up so a live key never reports zero.
- GET, EXISTS, MGET, numeric operations, and CAS treat expired keys as absent.
- Active cleanup may occur up to one timer tick after the deadline plus bounded
  queue and worker delay. Logical reads never expose expired values.

Steady-clock deadlines are process-local. Persisting and recovering absolute
expirations belongs to the persistence milestone.

## Back-pressure and failure behavior

BoundedTaskQueue has close-and-drain semantics. Blocking push is the normal
back-pressure path; push_for provides a bounded wait and rejection. Closing
wakes blocked producers and consumers. Consumers drain already accepted tasks
before returning end-of-stream.

Each worker catches every task exception. An optional exception hook is also
isolated so a failing hook cannot terminate a worker. If active coordination
fails, lazy expiration remains authoritative for command correctness.

## Complexity

| Operation | Expected complexity |
|---|---:|
| Schedule or update TTL | O(1) amortized |
| Advance an empty wheel | O(1) |
| Advance one occupied tick | O(k) for that slot |
| Validate/delete a due key | Average O(1) |
| Lazy expiration | Average O(1) |
| Queue submit/pop | O(1) |
| Full database scan | Never used for expiration |

The stats method still walks shards for a diagnostic storage summary; it is not
part of expiration scheduling or cleanup.

## Testing

memkv_concurrency_expiration_tests covers:

- Tick rounding, full rotations, and exactly-once wheel firing.
- Queue close/drain behavior and full-queue back-pressure.
- Fixed workers, graceful drain, exception isolation, and metrics.
- Missing, persistent, expiring, immediate, lazy, and active TTL semantics.
- A 10,000-key expiration storm.
- Concurrent SET/EXPIRE races and stale-timer ABA protection.

The storage stress suite remains regression coverage. ThreadSanitizer can be
enabled with MEMKV_ENABLE_TSAN on Linux.

## Benchmark scaffolding

memkv_expiration_benchmark exposes:

- ttl_overhead
- expiration_throughput
- worker_utilization
- scheduler_latency
- queue_latency

The harness accepts key count, TTL, tick, wheel size, worker count, and queue
capacity, and emits JSON. It measures actual runs; this document intentionally
contains no benchmark results or performance claims.
