# Milestone 8: Memory Management and Eviction

## Scope and guarantees

Milestone 8 adds deterministic logical memory accounting, a hard memory limit,
runtime usage diagnostics, no-eviction/LRU/LFU policies, TTL-aware reclamation,
WAL-coordinated eviction, recovery rebuild, focused tests, and a measured
benchmark executable. The storage engine remains authoritative. Policy indexes
contain copied keys only and every candidate is revalidated by key and version
before deletion.

This milestone does not add a slab allocator, RSS enforcement, general metrics,
replication, clustering, or the Milestone 9 benchmark framework.

## Accounting model

`MemoryAccounting` uses checked `uint64_t` arithmetic and records these
components separately:

- exact logical key and value lengths;
- deterministic object metadata (hash, version, and string objects);
- TTL metadata only while a deadline is active;
- policy metadata, including the advisory copied key;
- amortized bucket/object-reference bookkeeping;
- a fixed allocator-overhead estimate;
- a non-evictable store/shard baseline.

The total is a deterministic logical estimate, not RSS. It deliberately excludes
unused `std::string` capacity, hash-table reserve capacity after growth, timer
wheel callbacks, worker queues, WAL buffers, snapshot copies, C++ runtime state,
allocator fragmentation, and filesystem cache. Those exclusions keep charges
stable across standard-library implementations and make exact-limit tests
repeatable. `KVStore::validate_memory_accounting()` performs an O(n), debug-style
recomputation and compares every tracked component with storage.

Normal writes never scan the database. Insert, overwrite, delete, expiration,
restore, and eviction apply one checked old-charge/new-charge replacement after
the durable storage transition is known to commit. Failed validation, oversized
entries, rejected writes, and WAL failures do not change entry accounting.

## Limit semantics

- With limiting disabled, accounting remains active but no write is rejected.
- A fitting insert or overwrite commits normally.
- A shrinking overwrite always fits relative to its prior charge.
- A growing overwrite computes the exact delta before WAL append.
- An entry larger than the usable limit is rejected before candidate selection.
- The incoming key is excluded from victim selection, so an accepted write is
  never silently discarded immediately.
- `none`, no candidate, or insufficient reclaimed bytes returns
  `memory_limit_exceeded`; loops are bounded by `maximum_candidate_retries`.
- Low-watermark reclamation targets `maximum_bytes * percent / 100` with a
  quotient/remainder calculation that cannot overflow. If that percentage is
  below fixed non-evictable overhead plus the incoming entry, it is clamped to
  that reachable floor rather than falsely reporting insufficient memory after
  removing every candidate.
- Runtime limit or policy replacement is intentionally unsupported; selection
  occurs when a `KVStore` is constructed.
- Recovery bypasses fresh eviction decisions. It rebuilds accounting and cold
  policy state, then either fails startup (default) or exposes an over-limit
  store in `allow_over_limit` mode. New writes must bring it within policy.

`MSET`, `CAS`, numeric mutation, and `EXPIRE` enforce the hard limit, but do not
perform a separate reclamation transaction if they would require victims. They
return a clear memory error. `SET`, the primary value admission path, performs
transactional multi-victim reclamation.

## Policy interface

`EvictionPolicy` owns advisory metadata behind a policy-local mutex:

```text
on_insert / on_access / on_update / on_remove
select_candidate(excluded keys)
reset / diagnostics
```

No method returns a storage pointer, iterator, or view. `select_candidate`
returns an owned key. Stale policy keys are removed and retried; storage lookup
and the observed object version validate candidates. Policy state is rebuilt
from sorted live keys after recovery and is never replayed as historical truth.

### LRU

LRU uses `std::list<string>` for most-recent to least-recent order and an
`unordered_map` from key to list iterator. Successful GET/MGET and writes move
an existing node to the front. Misses never create nodes. Delete and expiration
erase the node. Insert, update, remove, and ordinary candidate selection are
O(1) average; excluding a bounded set can walk several tail nodes.

LRU is effective when recent reuse predicts future reuse. It adapts quickly to a
moving hot set, but scans can pollute the list and its node/hash allocations have
weaker locality than embedded intrusive metadata.

### LFU

LFU uses an ordered map of frequency buckets. Each bucket is a recency-ordered
list and an index maps keys to bucket/iterator locations. The lowest-frequency,
oldest key wins ties deterministically. Successful reads and writes increment
frequency; misses do nothing. Counters saturate safely.

After a configured number of policy operations, every frequency is divided by
two with a floor of one. Aging is O(n), deterministic, and prevents historically
hot keys from remaining protected forever. Other updates and candidate lookup
are O(log f), where `f` is the number of frequency buckets. LFU performs well for
stable popularity and hot-key workloads, but costs more per access than LRU and
adapts more slowly when popularity changes.

| Property | LRU | LFU |
|---|---|---|
| Signal | recent access | access frequency plus recency |
| Hit ratio strength | changing locality | stable skew / hot keys |
| Access update | O(1) average | O(log f) |
| Candidate | O(1) average | O(log f) |
| Metadata | list node + hash index | frequency bucket + list node + hash index |
| Scan behavior | susceptible to pollution | generally more resistant |
| Hot-set change | fast adaptation | decay-controlled adaptation |

## Eviction transaction and WAL

```mermaid
sequenceDiagram
    participant C as Command thread
    participant E as Eviction manager
    participant P as Policy
    participant W as WAL
    participant S as Storage shards
    C->>E: prepared SET charge and excluded incoming key
    E->>S: scan expired records under pressure
    E->>P: select bounded live candidates
    E->>S: validate key and version
    C->>W: append one record (victim erases + incoming put)
    W-->>C: durability completion
    C->>S: erase validated victims
    C->>S: publish incoming object
    C->>E: replace charges and policy state
    C-->>C: publish success
```

The WAL record's reserved purpose byte distinguishes an eviction transaction.
A reserved shard ID means that contained keys may map to different shards; the
existing mutation payload format is unchanged, so version-1 user records remain
readable. Replay derives each mutation's shard from its key and never chooses
new victims. Snapshot capture occurs after completed transactions and therefore
cannot contain a durably evicted victim.

Atomicity model:

- Eviction is not exposed as a standalone command; it is part of admission.
- Victim deletes and the incoming put are one checksummed WAL record.
- No victim is removed before the complete record satisfies the configured WAL
  flush policy.
- A crash before record completion replays neither change; a complete record
  replays deletes then the put.
- A crash after append but before memory publication replays the committed final
  state. A crash after publication but before response may cause a client retry,
  matching the existing indeterminate-response model.
- Storage capacity, versions, candidates, and accounting arithmetic are
  validated before append. Post-append publication uses non-throwing pointer
  moves, swaps, erases, and integer updates.

## TTL, snapshot, and recovery

Expired entries are scanned before live policy candidates when a SET is under
pressure. Lazy and active expiration use the same global mutation gate and
normal WAL erase path, then remove policy/accounting state once. Candidate
version validation handles an entry that changed after selection. Eviction never
changes a surviving key's deadline, and near-expiry live keys receive no extra
preference.

Snapshot capture takes the mutation gate before acquiring all shard shared locks.
This makes a compound eviction/write invisible until complete and retains the
Milestone 7 point-in-time guarantee. Disk serialization still occurs after
locks are released.

Recovery restores snapshot/WAL values without emitting WAL, skips expired
values, accounts each applied final state, then performs one deterministic
sorted rebuild. LRU entries are cold and ordered lexicographically; LFU entries
start at frequency one with the same deterministic recency order. Access history
is not persisted.

## Concurrency and shutdown

Lock order is:

1. global mutation/eviction gate for every mutating operation and snapshot
   capture;
2. one or more shard locks while candidate/storage state is inspected;
3. WAL submission while mutation state is stable;
4. policy-local lock for advisory updates.

Reads take a shard shared lock and then briefly take only the policy lock.
Candidate selection releases the policy lock before storage validation. WAL and
policy code never calls back into storage. The mutation gate prevents two
eviction cycles, TTL cleanup, DELETE, or SET from deleting the same entry.

Shutdown first stops snapshot work, then destroys storage. `KVStore` destruction
joins the expiration scheduler/worker pool before policy/accounting objects are
released, while the WAL sink is still alive. `PersistentStore::close()` remains
idempotent.

## Configuration

| Key | Default | Validation / behavior |
|---|---:|---|
| `memory_limit_enabled` | `false` | enables admission control |
| `maximum_memory_bytes` | 256 MiB | nonzero when enabled |
| `eviction_policy` | `none` | `none`, `lru`, or `lfu` |
| `eviction_batch_size` | 16 | positive selection/reclamation chunk |
| `maximum_candidate_retries` | 128 | positive hard retry bound |
| `lfu_decay_interval` | 10000 | positive policy-operation count |
| `low_watermark_percent` | 100 | integer from 1 through 100 |
| `oversized_entry_behavior` | `reject` | only supported behavior |
| `recovery_memory_behavior` | `fail_startup` | or `allow_over_limit` |
| `memory_accounting_validation` | `false` | enables the O(n) debug recomputation API; disabled calls return `invalid_argument` |

## Tests and benchmark

`unit.memory` covers payload/component accounting, overflow/underflow,
binary and empty values, larger/smaller overwrites, delete,
hard-limit/no-eviction rejection, oversized entries, low-watermark batch
reclamation, LRU read recency, LFU frequency and decay, TTL cleanup, concurrent
writers under eviction pressure, precommit fault injection, WAL failure,
background-start failure, eviction statistics, and full recomputation.

`integration.memory_persistence` verifies that an eviction is represented in
the WAL, excluded from a subsequent snapshot, not resurrected by snapshot-plus-
WAL recovery, followed by an exact accounting rebuild, and subject to explicit
fail-startup/allow-over-limit recovery behavior.

`memkv_eviction_benchmark` is separate from tests. It accepts LRU/LFU, fixed
dataset/value/operation counts, a repeatable seed, and uniform, Zipfian-like,
hot-key, or scan access. It reports measured throughput, P50/P95/P99 latency,
hit ratio, evicted keys, logical memory, and policy metadata overhead. Setup is
outside the measured interval. No benchmark result is committed or claimed.

## Known limitations

- Logical accounting is deliberately portable and deterministic, not allocator
  usable-size or process RSS accounting.
- Policy structures use node-based standard containers and duplicate a key in
  their index; a future intrusive index could improve cache locality.
- Mutations share one admission gate when memory management is active. Sharded
  reads remain concurrent, but mutation scalability is intentionally traded for
  a simple global hard-limit and compound durability invariant.
- Policy access history is cold after restart.
- Runtime policy/limit changes are not supported.
