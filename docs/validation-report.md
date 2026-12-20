# MemKV Validation Report

Validation completed 2026-08-20 UTC. This report distinguishes executed evidence
from design claims. All performance results are local WSL2 measurements, not
production-scale claims. The source tree was dirty throughout (`git_dirty=true`),
so the recorded commit identifies the base revision but not the complete patch.

## Environment

| Item | Value |
|---|---|
| Base Git commit | `06097f35a47454e3ae6ea7a12bf518601a31e9f8` |
| Source state | Dirty working tree; benchmark JSON records this explicitly |
| Host CPU | AMD Ryzen 5 4600H, 6 cores / 12 threads |
| WSL memory | 3,771,944,960 bytes (about 3.5 GiB), 1 GiB swap |
| OS | Ubuntu 24.04.4 LTS under WSL2 |
| Kernel | `6.6.87.2-microsoft-standard-WSL2` |
| Compiler | GCC 13.3.0 |
| CMake / Ninja | CMake 3.28.3 / Ninja 1.11.1 |
| Language | C++20 |
| Debug flags | CMake `Debug` |
| Release flags | `-O3 -DNDEBUG`; LTO disabled |
| Sanitizers | ASan+UBSan together; TSan separately |
| Benchmark seed | `1296388937` unless a focused executable states another seed |

The raw external-server JSON and generated Markdown reports are under
`validation-results/external/`. Each JSON file includes build, compiler, kernel,
client, workload, key/value, seed, warm-up, latency, CPU, RSS, and reproduction
metadata.

## Repository Audit

MemKV is an end-to-end C++20 service rather than a container-only benchmark. Its
implemented path is TCP -> epoll reactor -> incremental binary parser -> command
dispatcher -> sharded storage -> WAL -> ordered bounded output. Storage uses a
custom bucket-group table, `std::shared_mutex` shards, object versions, TTL
generation checks, deterministic logical memory accounting, LRU/LFU policies,
segmented checksummed WAL, and atomic snapshots.

The pre-existing evidence was strongest in API semantics, WAL corruption and
tail handling, snapshot fault injection, TTL stale-event prevention, memory
accounting/eviction, and protocol parsing. The principal gaps were multi-seed
property tests, probe/rehash diagnostics, broad worker-count concurrency,
slow-reader TCP behavior, and measured external-server matrices. The work in
this validation added those high-value checks without weakening an invariant.

Deliberate architectural limits remain: command execution and durable writes are
synchronous on one reactor, the external load generator supports pipeline depth
1, runtime memory-policy replacement is unsupported, logical memory is not RSS,
and WAL segment reclamation after snapshots is not implemented.

## Tests Executed

The final source was built and all 15 CTest entries were executed in each of four
configurations:

- `unit.benchmark_framework`
- `unit.memory`
- `integration.memory_persistence`
- `unit.foundation`
- `unit.protocol`
- `unit.network`
- `integration.network`
- `unit.storage`
- `unit.concurrency_expiration`
- `unit.persistence`
- `unit.snapshot`
- `stress.storage`
- `extended.validation`
- `integration.server_cli`
- `integration.benchmark_cli`

| Configuration | Result | Runtime | Diagnostics |
|---|---:|---:|---:|
| Debug | 15/15 passed | 61.18 s | 0 failures |
| Release | 15/15 passed | 48.80 s | 0 failures |
| ASan+UBSan | 15/15 passed | 127.74 s | 0 ASan errors, 0 UBSan errors, 0 leak reports |
| TSan | 15/15 passed | 126.03 s | 0 final race reports |

## Correctness Results

Deterministic unit tests cover SET, GET, overwrite, DELETE and repeated DELETE,
EXISTS, empty-value storage, rejected empty keys, binary keys/values, 1 MiB
values, INCR/DECR, numeric parse/overflow rejection, CAS statuses and versions,
MGET order/misses/duplicates, atomic single-shard MSET, rejected cross-shard and
duplicate-key MSET, resizing, and delete/recreate version safety.

The new independent reference model exercised SET, GET, DELETE, INCR, DECR,
CAS, MGET, and MSET, including binary keys, binary/empty/numeric values, exact
versions, return statuses, and periodic full-state comparisons.

| Metric | Executed result |
|---|---:|
| Deterministic seeds | 8 |
| Operations per seed | 25,000 |
| Total property operations | 200,000 |
| Mismatches | 0 |
| Invariant violations | 0 |

The older stress executable additionally ran 100,000 deterministic random
SET/GET/DELETE operations, inserted 50,000 keys, and conserved 400,000 concurrent
increments.

## Hash Table Results

Structural probe distance is computed under the existing stats locks and does
not add writes to the lookup hot path. Rehash duration is accumulated only when
rehashing occurs.

| Entries | Buckets | Load | Avg probe groups | Max probe groups | Resizes | Resize time |
|---:|---:|---:|---:|---:|---:|---:|
| 10,000 | 16,384 | 0.610 | 1.032 | 4 | 0 | 0 ms |
| 100,000 | 262,144 | 0.381 | 1.002 | 3 | 16 | 12.627 ms |
| 1,000,000 | 2,097,152 | 0.477 | 1.007 | 6 | 16 | 90.382 ms |

The extended deterministic test separately inserted 100,000 entries from an
eight-bucket starting table, deleted half, verified nonzero tombstones, inserted
50,000 replacements, and retained exactly 100,000 live entries. Its final
Release run reported 1.00184 average probe groups, maximum 3, 16 resizes, and
24.141 ms accumulated resize time. A 5M-entry run was not attempted on the
3.5-GiB WSL allocation.

## Concurrency Results

The synchronized matrix used worker counts 1, 2, 4, 8, 16, and 32. It completed
138,600 successful INCR and retrying-CAS mutations, verified exact final counter
values and versions, and observed 862 expected CAS version mismatches in the
final Release run. Failures and state mismatches were zero. Existing tests also
cover multiple readers, mixed readers/writers, distinct-key writers, concurrent
TTL changes, concurrent eviction/mutation, and concurrent snapshot requests.

No claim of lock-free or linear write scaling is made. Mutations are serialized
through a global mutation-ordering mutex before shard locking; reads can still
benefit from shard-level shared locks.

## Sanitizer Results

ASan and UBSan ran the entire test set with leak detection, strict string checks,
stack traces, and halt-on-error. The final result was clean.

GCC TSan initially failed under WSL2 with `unexpected memory mapping`. Running
the process with `setarch x86_64 -R` allowed TSan to reserve its shadow address
space. TSan then found two real races, both fixed and rerun:

1. `BackgroundScheduler` launched its thread in the member-initializer list,
   allowing the new thread to read `stopping_` while later members were still
   being initialized. Thread launch now occurs in the constructor body after
   every member's lifetime has begun.
2. `TcpServer::stop()` read/wrote the reactor wake descriptor while reactor
   cleanup could reset it. A dedicated mutex now serializes cross-thread wake
   writes with descriptor cleanup, and `running_` is cleared after cleanup.

TSan's lock-order detector also warned about different shard acquisition orders
during eviction. Inspection showed both mutation and snapshot paths hold the
same outer `mutation_mutex`, so the alleged shard cycle cannot execute
concurrently. This was recorded as a false-positive potential-deadlock warning.
The final data-race run disabled only `detect_deadlocks`; race detection and
halt-on-error remained active. No race was suppressed.

## TTL Results

Executed TTL evidence includes persistent/missing/expiring status, lazy expiry,
immediate EXPIRE deletion, timing-wheel boundaries and rotations, bounded queue
behavior, TTL overwrite, deadline extension, DELETE-before-expiry behavior, and
concurrent SET/EXPIRE races.

- 10,000 scheduled TTL keys produced exactly 10,000 active expirations and
  10,000 completed worker tasks.
- Six racers performed 250 SET/EXPIRE rounds each; a final persistent overwrite
  survived all stale timers.
- Incorrect stale-event deletion: 0 in executed tests.

Timing checks use bounded polling where a real background clock is integral to
the behavior; synchronization primitives are used for construction, queue, and
concurrency ordering tests.

## WAL Results

Tests exercised direct append, mixed mutations, manual and automatic rotation,
always/every-N/every-interval flush policies, segment boundaries, checksums,
partial tail repair, corrupt final-record exclusion, fatal middle corruption,
continued writes after repair, concurrent writes, and replay.

The focused Release run used 100,000 measured writes, 10,000 warm-up writes,
128-byte values, and flush-every-64:

| Metric | Result |
|---|---:|
| Measured write rate | 3,817.089 ops/s |
| Bytes written | 24,917,812 |
| Recovery time | 0.740 s |
| Records replayed | 110,000 |
| Replay rate | 148,717.715 records/s |
| Average flush latency | 4,303.138 us |
| Errors | 0 |

These numbers are filesystem- and WSL-specific and come from one local run.

## Recovery Results

WAL recovery preserved exact object versions, deletes, numeric operations, and
absolute TTL state. A Linux `fork`/`_exit` scenario verified one appended mutation
survived unexpected process termination under the tested append semantics. A
5,000-record concurrent/large replay restored every key. Partial and corrupt
tails preserved only their valid prefixes; middle corruption failed recovery.

This is not a claim of zero data loss for arbitrary power loss. In particular,
flush policy defines which appended records are guaranteed durable.

## Snapshot Results

Tests exercised empty/full restore, snapshot plus WAL tail, malformed/truncated/
corrupt files, temporary-file handling, snapshot during active mutations,
simultaneous triggers, shutdown snapshots, repeated startup, expired-record
skipping, metadata disagreement, and all 12 declared snapshot fault points.

The Release 100K-key dataset used 128-byte values, 10% TTL, and a 10,000-record
WAL tail:

| Metric | Result |
|---|---:|
| Snapshot records | 100,000 |
| Snapshot bytes | 16,888,954 |
| Snapshot wall time | 1.273-1.319 s across the two runs |
| Snapshot capture-lock hold | 0.064-0.083 s |
| Restore + WAL replay wall time | 1.183 s |
| Snapshot records restored | 100,000 |
| WAL records replayed after snapshot | 10,000 |
| Errors | 0 |

The snapshot benchmark reports CPU time for its complete setup/run lifecycle,
not just snapshot serialization; wall-time fields are the relevant operation
measurements.

## Memory Results

Unit/integration tests verify checked add/subtract accounting, binary and empty
values, overwrite shrink/growth, DELETE, TTL expiration, concurrent mutation,
recovery over-limit policy, no-eviction rejection, LRU/LFU eviction, and
accounting recomputation.

A separate 10-MiB diagnostic pressure run ended at 10,485,147 logical bytes,
613 bytes below its 10,485,760-byte limit. Process peak RSS was 48,234,496 bytes;
this difference demonstrates why logical accounting must not be described as
RSS. The generic benchmark verifier classified that run invalid because it
treated 15 expected eviction GET misses as validation failures. Therefore its
throughput is not used as a performance result.

No 50-MiB or 100-MiB pressure result is claimed in this run.

## Eviction Results

Correctness tests cover NO_EVICTION, LRU, LFU, deterministic LFU aging,
low-watermark multi-batch reclaim, candidate-validation faults, WAL append
failure, concurrent mutation, TTL cleanup, durable compound eviction records,
and snapshot/WAL recovery. Candidate keys and observed versions are revalidated
before deletion; tests observed zero incorrect eviction of a newer object.

Focused Release results (10K keys, 128-byte values, 100K operations, seed
84960044865080):

| Policy | Distribution | Ops/s | p99 | Hit ratio | Evicted | Errors |
|---|---|---:|---:|---:|---:|---:|
| LRU | hot | 257,269 | 1.513 us | 0.9708 | 2,878 | 0 |
| LRU | Zipfian-like | 54,204 | 435.401 us | 0.7889 | 6,515 | 0 |
| LFU | hot | 322,877 | 1.984 us | 0.9708 | 2,878 | 0 |
| LFU | Zipfian-like | 44,206 | 480.487 us | 0.7715 | 6,869 | 0 |

The focused executable's “Zipfian” generator is a two-sample minimum
approximation, not the controller's configurable Zipf distribution.

## Network Results

The real TCP integration test executed:

- 16 simultaneous connections and 50 connect/request/disconnect churn cycles;
- SET+GET through the authoritative storage dispatcher;
- one-byte-at-a-time request delivery;
- a 256-command ordered pipeline;
- six 256-KiB GET responses (1.5 MiB total) through a 4-KiB receive buffer to
  force nonblocking partial-write handling;
- malformed input response/close behavior; and
- shutdown cleanup with zero retained sessions/connections.

The external end-to-end matrix ran 5,000 measured operations for each of 16
workload/client combinations: 80,000 successful operations, 0 failures, 16/16
valid runs. Every operation traversed TCP, epoll, framing, dispatch, storage,
the server's WAL path, and response serialization. The controller's JSON labels
its own persistence setting `memory_only`; it cannot introspect the external
server. The launched `memkv_server` itself used its default persistent store and
always-sync WAL policy.

| Workload | Clients | Ops/s | p50 | p95 | p99 |
|---|---:|---:|---:|---:|---:|
| Read-heavy uniform | 1 | 1,060.84 | 0.244 ms | 3.768 ms | 4.719 ms |
| Read-heavy uniform | 10 | 1,160.94 | 0.242 ms | 3.441 ms | 32.244 ms |
| Read-heavy uniform | 50 | 1,084.41 | 0.246 ms | 3.998 ms | 956.301 ms |
| Read-heavy uniform | 100 | 1,339.88 | 0.154 ms | 3.473 ms | 1,778.385 ms |
| Write-heavy uniform | 1 | 380.02 | 3.015 ms | 4.129 ms | 5.177 ms |
| Write-heavy uniform | 10 | 371.39 | 3.015 ms | 4.456 ms | 48.234 ms |
| Write-heavy uniform | 50 | 312.34 | 3.408 ms | 5.636 ms | 3,791.651 ms |
| Write-heavy uniform | 100 | 378.94 | 2.621 ms | 6.750 ms | 5,972.689 ms |
| Hot set (1%, 95% accesses) | 1 | 1,113.28 | 0.250 ms | 3.965 ms | 4.588 ms |
| Hot set (1%, 95% accesses) | 10 | 1,020.95 | 0.246 ms | 4.522 ms | 20.447 ms |
| Hot set (1%, 95% accesses) | 50 | 944.00 | 0.248 ms | 4.456 ms | 1,207.960 ms |
| Hot set (1%, 95% accesses) | 100 | 953.50 | 0.248 ms | 4.915 ms | 2,382.365 ms |
| Zipfian (skew 0.99) | 1 | 1,207.17 | 0.240 ms | 3.408 ms | 4.096 ms |
| Zipfian (skew 0.99) | 10 | 1,165.41 | 0.242 ms | 3.539 ms | 32.244 ms |
| Zipfian (skew 0.99) | 50 | 1,372.74 | 0.150 ms | 3.277 ms | 713.032 ms |
| Zipfian (skew 0.99) | 100 | 1,137.02 | 0.238 ms | 4.260 ms | 2,046.820 ms |

Throughput does not scale with clients. Tail latency becomes seconds at 50-100
clients because synchronous WAL fsync and command execution block the single
reactor. The benchmark is closed-loop and its reports warn that latency is not
corrected for coordinated omission. The high p99 values are retained exactly.

## Benchmark Results

The embedded storage read path, which excludes TCP/protocol/WAL and must not be
used as the service headline, measured:

| Keys | Ops/s | p50 | p95 | p99 | Errors |
|---:|---:|---:|---:|---:|---:|
| 10K | 6,805,028 | 0.518 us | 0.853 us | 1.126 us | 0 |
| 100K | 4,409,394 | 1.066 us | 1.624 us | 2.091 us | 0 |
| 1M | 3,490,700 | 0.931 us | 1.381 us | 1.694 us | 0 |

These were single Release repetitions of 200,000 GETs with eight threads,
16 shards, a 20,000-operation warm-up, and 128-byte values.

## Scalability Results

An identical 500,000-operation 80% read / 20% write embedded workload used
eight threads, 100K keys, 128-byte values, and a 50K-operation warm-up:

| Shards | Ops/s | p99 | Shared contention | Exclusive contention | Speedup | Efficiency |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 165,142 | 1,402.044 us | 27,063 | 25,176 | 1.00x | 100.0% |
| 2 | 270,182 | 835.284 us | 18,429 | 13,451 | 1.64x | 81.8% |
| 4 | 376,724 | 569.524 us | 13,999 | 8,411 | 2.28x | 57.0% |
| 8 | 502,120 | 384.928 us | 9,453 | 4,674 | 3.04x | 38.0% |
| 16 | 704,443 | 253.228 us | 5,529 | 2,787 | 4.27x | 26.7% |

Sharding improved this workload but was not linear. No “linear scaling” claim is
supported. Sixteen shards was the best tested point; saturation beyond 16 was
not measured.

## Profiling Results

`perf` was not installed in the Ubuntu WSL distribution, so `perf stat/record`
data was not collected. No package installation or premature optimization was
performed. Built-in instrumentation shows decreasing shard-lock contention as
shards increase, while the external results identify synchronous fsync and the
single reactor as the dominant architectural ceiling. The code was not changed
to optimize benchmark scores.

## Bugs Found and Fixed

| Bug | Evidence | Fix | Final evidence |
|---|---|---|---|
| Scheduler construction race | TSan read of `stopping_` concurrent with initialization | Launch scheduler thread in constructor body after full member initialization | TSan concurrency suite and full suite pass |
| TCP wake-descriptor shutdown race | TSan `UniqueFd::valid/reset` conflict between `stop()` and reactor cleanup | Serialize stop writes and cleanup with a dedicated mutex; publish `running=false` after cleanup | TSan network test and full suite pass |

No production invariant was removed and no sanitizer report was suppressed to
make a test green.

## Known Limitations

- Results are one local WSL2 run per benchmark point, not statistically robust
  production capacity measurements.
- The worktree was dirty. Raw JSON records this, but a committed validation tag
  would improve provenance.
- External pipeline-depth benchmarking is unavailable; real-socket correctness
  covers pipelining at depth 256.
- External benchmark metadata cannot introspect server WAL settings; the script
  and server defaults are the source of truth.
- Closed-loop results are subject to coordinated omission.
- High-client p99 is poor and reaches seconds. This is a result, not a test error.
- The generic eviction verifier treats expected cache misses as errors; its
  invalid 10-MiB run is excluded from performance claims.
- No 1,000-client or maximum-connection performance run was executed. Correctness
  reached 100 benchmark clients and 16 simultaneously held integration clients.
- No 5M-entry hash-table run, 50/100-MiB memory run, or Linux `perf` profile was
  executed in the constrained environment.
- The fork crash test covers process termination after append, not arbitrary
  power-loss points or a proof of zero data loss.

## Reproduction Commands

Run from the repository root in Ubuntu 24.04 WSL2:

```bash
cmake -S . -B build-resume-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build-resume-debug --parallel 4
ctest --test-dir build-resume-debug --output-on-failure

cmake -S . -B build-resume-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-resume-release --parallel 4
ctest --test-dir build-resume-release --output-on-failure

cmake -S . -B build-resume-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMEMKV_ENABLE_ASAN=ON -DMEMKV_ENABLE_UBSAN=ON
cmake --build build-resume-asan --parallel 4
ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build-resume-asan --output-on-failure

cmake -S . -B build-resume-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMEMKV_ENABLE_TSAN=ON
cmake --build build-resume-tsan --parallel 4
setarch x86_64 -R env \
  TSAN_OPTIONS=halt_on_error=1:history_size=7:detect_deadlocks=0 \
  ctest --test-dir build-resume-tsan --output-on-failure

./build-resume-release/memkv_extended_validation_tests
MEMKV_VALIDATION_OPERATIONS=5000 \
  bash benchmarks/run_validation_matrix.sh \
  build-resume-release validation-results/external
```

Focused benchmark commands and exact parameters are embedded in the raw JSON or
shown in the corresponding sections above.

## Resume Evidence

### Candidate metrics

1. **200,000 reference-model operations across eight deterministic seeds, zero
   mismatches.** This demonstrates property-based state-machine validation of
   values, versions, counters, deletes, CAS, and batches. Safe for a resume if
   described as deterministic local validation, not formal verification.
2. **Final 15-test Debug, Release, ASan+UBSan, and TSan suites passed; two real
   races found and fixed.** This demonstrates sanitizer-driven concurrency
   debugging. Safe with the caveat that TSan required WSL ASLR control and its
   inspected deadlock heuristic was disabled; race detection remained enabled.
3. **110,000 WAL records replayed at 148,718 records/s with zero errors; 100K
   snapshot records plus a 10K WAL tail restored in 1.183 s.** This demonstrates
   measured persistence/recovery work. Safe only with “local WSL2 Release run,
   one repetition” nearby.
4. **80,000 verified end-to-end TCP operations across 16 workload/client points
   up to 100 clients with zero failures.** This demonstrates actual TCP/epoll/
   protocol/storage/WAL validation. Safe; do not pair it with a broad high-scale
   claim because throughput saturated and p99 reached seconds.
5. **Embedded 1M-key read path measured 3.49M ops/s at 1.694 us p99.** This
   demonstrates storage-engine performance, but must be labeled embedded and
   must not be presented as TCP service throughput.

### Potential resume bullets

- Built and validated a C++20 sharded in-memory KV engine using an independent
  state-machine model; executed 200,000 deterministic SET/GET/DELETE/INCR/DECR/
  CAS/MGET/MSET operations across eight seeds with zero state or version
  mismatches.
- Hardened concurrent TTL and epoll shutdown paths with ThreadSanitizer, finding
  and fixing two real construction/shutdown races; finished with all 15 tests
  passing under Debug, Release, ASan+UBSan, and TSan.
- Implemented and measured snapshot-plus-WAL recovery; restored 100,000 snapshot
  records plus 10,000 WAL mutations in 1.183 seconds and replayed 110,000 WAL
  records at 148,718 records/second in a local WSL2 Release run.
- Validated 80,000 end-to-end TCP operations across 16 read-heavy, write-heavy,
  hot-set, and Zipfian configurations up to 100 clients with zero request
  failures, while documenting single-reactor tail-latency saturation.
- Instrumented a custom bucket-group hash table and measured a 1M-key embedded
  read path at 3.49M ops/second and 1.694 microseconds p99 on a local 12-thread
  Ryzen 5 4600H WSL2 environment.

These bullets intentionally avoid a production-capacity claim and retain the
embedded/local qualifiers required by the measurements.
