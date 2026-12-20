# Milestone 9: Performance Engineering

## Scope and status

Milestone 9 adds an isolated benchmark controller, reusable measurement library,
deterministic load generator, bounded mergeable latency histogram, Linux process
monitor, structured result writers, report generator, and deterministic tests.
It does not change storage, WAL, snapshot, TTL, eviction, network, or shutdown
semantics.

No performance result is committed as a universal claim. A result is meaningful
only with the environment, configuration, seed, raw result, and reproduction
command recorded by that run.

The executable is `memkv_benchmark`. The older feature-specific executables
remain useful microbenchmarks:

- `memkv_storage_benchmark`
- `memkv_expiration_benchmark`
- `memkv_wal_benchmark`
- `memkv_snapshot_benchmark`
- `memkv_eviction_benchmark`

Numbers from a microbenchmark must not be compared directly with client-observed
end-to-end throughput. The report labels the classification.

## Architecture

```mermaid
flowchart LR
    CLI["CLI + validation"] --> Controller["Benchmark controller"]
    Controller --> Setup["Dataset setup"]
    Setup --> Warmup["Warm-up (excluded)"]
    Warmup --> Start["Coordinated start barrier"]
    Start --> Clients["Per-client generators"]
    Clients --> Target{"Target mode"}
    Target -->|microbenchmark| Store["KVStore / persistence component"]
    Target -->|embedded| Codec["ProtocolSession"]
    Codec --> Pool["Bounded ThreadPool"]
    Pool --> Store
    Target -->|external| TCP["TCP protocol client"]
    Clients --> Hist["Per-client histograms"]
    Controller --> Monitor["Process monitor"]
    Hist --> Merge["Histogram merge"]
    Monitor --> Merge
    Merge --> JSON["Atomic JSON or CSV"]
    Merge --> Markdown["Measured Markdown report"]
```

The library is split into:

- `framework.cpp`: CLI validation, deterministic generation, histogram, basic
  statistics.
- `runner.cpp`: phase lifecycle, clients, direct/embedded/external execution,
  persistence scenarios, verification, process monitoring.
- `report.cpp`: environment capture, JSON/CSV serialization, console summary,
  atomic publication, and Markdown generation.

Production APIs are consumed as ordinary clients. There are no storage-engine
benchmark shortcuts and no persistence feature is silently disabled.

## Controller lifecycle and cancellation

```mermaid
stateDiagram-v2
    [*] --> Validate
    Validate --> Setup
    Setup --> Warmup
    Warmup --> Measure
    Measure --> Cooldown
    Cooldown --> Repeat: repetitions remain
    Repeat --> Setup
    Cooldown --> Merge: final repetition
    Merge --> Publish
    Publish --> [*]
    Validate --> Failed: invalid arguments
    Setup --> Failed: setup or server failure
    Warmup --> Failed: cancellation or corruption
    Measure --> Failed: widespread failures or corruption
    Failed --> PublishPartial: preserve diagnostics
    PublishPartial --> [*]
```

Every client is owned by a `std::jthread`; no thread is detached. A barrier
coordinates the measurement start. Fixed-duration clients stop at the common
deadline. Warm-up uses the configured client count and selected direct,
embedded-protocol, or external TCP path; it has its own coordinated start and
its failures abort the repetition. Mutating warm-up state is restored to the
deterministic preloaded dataset before measurement. Fixed-operation budgets are
divided deterministically without losing remainder operations. All threads are
joined before reporting.

The current command-line executable stops early for a client when widespread
errors make its measurements unreliable. The run remains invalid, error
categories are preserved, and exit status is non-zero. Process-signal
cancellation is a documented extension point; it is not installed as a second
production signal subsystem in this milestone.

## Execution modes

### Microbenchmark

`--mode microbenchmark` calls a component API directly and excludes network
overhead. Supported controller scenarios are:

- `storage_get`
- `storage_set`
- `storage_delete`
- `storage_mixed`
- `ttl`
- `eviction` (configure a memory limit and policy)
- `wal_append`
- `wal_replay`
- `snapshot_create`
- `snapshot_restore`

The feature-specific executables provide additional focused WAL flush/rotation,
expiration scheduler, snapshot runtime-impact, and eviction-policy scenarios.

### Embedded protocol mode

`--mode embedded` includes request encoding, incremental production protocol
parsing, dispatch, a bounded production thread pool, storage execution, response
serialization, and response validation. Each logical client has an independent
session and generator.

Embedded mode is production-inspired but is not the TCP end-to-end path. The
Milestone 2 production process currently owns a raw-byte `TcpServer` handler and
does not emit protocol responses or route storage commands. Embedded reports
therefore carry an explicit warning that the epoll reactor is absent. This avoids
claiming a path that does not exist and avoids changing production semantics for
benchmark convenience.

```mermaid
sequenceDiagram
    participant C as Client worker
    participant P as ProtocolSession
    participant Q as Bounded ThreadPool
    participant S as KVStore
    C->>C: Select deterministic operation/key
    C->>C: Encode request (outside latency)
    C->>P: Start clock; process frame
    P->>P: Parse and validate
    P->>Q: Submit command
    Q->>S: Execute storage operation
    S-->>Q: Typed result
    Q-->>P: Command response
    P-->>C: Serialized response
    C->>C: Validate ID/status; record latency
```

### External-server mode

`--mode external` creates independent TCP connections to `--host`/`--port`,
uses the version-1 binary protocol, validates response magic/version/request ID,
honors the request timeout, and classifies connection, timeout, protocol, and
server errors. `--connection-reuse false` measures connection churn; the default
reuses one connection per client.

```mermaid
sequenceDiagram
    participant B as Benchmark process
    participant N as TCP stack
    participant E as External server
    B->>N: connect (or reuse)
    B->>E: encoded request
    E-->>B: complete response frame
    B->>B: validate request ID and status
    B->>B: record client-observed latency
```

The production server implements the documented storage protocol and bounded
response path, so external mode runs end-to-end tests against `memkv_server`.
A timeout, malformed response, request-ID mismatch, or server error makes the
run invalid and returns non-zero. No missing measurement is replaced with zero.

## Load generation

Each client owns a deterministic xorshift generator seeded from the recorded
global seed and client index. There is no global random-generator mutex. Keys and
values are deterministically materialized in per-client reusable buffers before their
operation timer starts. Request selection,
key selection, string materialization, and protocol encoding are outside the
reported operation latency; protocol parsing, worker queueing, storage, and
response generation are inside embedded latency. External latency covers the
scheduled arrival (open loop) or send start (closed loop) through a validated
response.

Supported distributions:

- Uniform: independent selection across the full key space.
- Zipfian: deterministic power-law approximation with configurable skew in
  `(0, 1)`.
- Sequential: cycling increasing keys, offset by client.
- Hot set: configurable hot fraction and access probability.
- Changing hot set: the same window rotates at a configurable interval.

Operation percentages for GET, SET, DELETE, and TTL must sum to 100. Presets are
expressed through normal options, for example:

```text
read-heavy:  --get-percent 95 --set-percent 4  --delete-percent 1 --ttl-percent 0
write-heavy: --get-percent 20 --set-percent 70 --delete-percent 10 --ttl-percent 0
balanced:    --get-percent 50 --set-percent 40 --delete-percent 10 --ttl-percent 0
TTL-heavy:   --get-percent 20 --set-percent 20 --delete-percent 0 --ttl-percent 60
```

TTL operations refresh a preloaded key with a short TTL through `KVStore::expire`
or the protocol `EXPIRE` command. Verification confirms that the key is in the
expiring state. Lookup-before/after-expiration, cleanup pressure, and
scheduler-specific costs remain separately measurable with
`memkv_expiration_benchmark`.

## Closed-loop and open-loop models

Closed loop sends the next request only after the preceding response. It is
appropriate for client-observed latency and maximum sustainable throughput, but
stalls reduce offered load and can hide queueing delay. Closed-loop reports are
explicitly marked as uncorrected for coordinated omission.

Open loop uses `--arrival open-loop --rate-limit N`. Each client receives an
equal fraction of the total arrival rate and records latency from the intended
arrival time. Late arrivals are counted. The lateness backlog is bounded by
`--maximum-lateness-queue`; excess scheduled arrivals are counted as dropped
rather than growing an unbounded client queue. Open- and closed-loop results are
not equivalent and must not be combined.

## Latency and statistics

Latency uses `std::chrono::steady_clock` and integer nanoseconds. Each client
updates only its own histogram. Histograms merge after clients stop; client
percentiles are never averaged.

The histogram has fixed memory (3,776 counters). Values below 64 ns are exact;
larger values use 64 logarithmic sub-buckets per power of two. The maximum
relative quantization error is approximately 1.6%. Count, minimum, maximum,
arithmetic mean, and population standard deviation use only validated successful
completions; failed attempts remain in error and throughput counters but never
pollute latency distributions.
Percentiles use nearest rank over the merged bucket counts. Results report:

- count, minimum, maximum, mean, standard deviation;
- P50, P90, P95, P99;
- P99.9 only with at least 1,000 samples.

P99.9 is `null`, not zero, when sample size is insufficient. All units are
explicit. Aggregate repetition latency merges histograms; repetition P99 values
are retained independently and are not averaged into a fictitious global P99.

```mermaid
flowchart LR
    O1["Client 1 samples"] --> H1["Histogram 1"]
    O2["Client 2 samples"] --> H2["Histogram 2"]
    ON["Client N samples"] --> HN["Histogram N"]
    H1 --> M["Bucket-wise merge"]
    H2 --> M
    HN --> M
    M --> P["Nearest-rank percentiles"]
```

## Throughput and errors

Only the measurement interval contributes. Setup and warm-up are excluded.
Successful throughput is:

```text
validated successful responses / measurement seconds
```

The report separately preserves attempted, server-accepted (when observable),
successful, failed, late, and dropped work. Failed operations never contribute
to successful throughput. Bytes sent/received and per-operation throughput are
also reported. A zero or missing interval produces `null`, not division by zero.

Errors are categorized as connection, timeout, protocol, validation, server,
and internal errors. A response counts as successful only after its protocol
header and request ID are valid.

## CPU, memory, threads, and contention

On native Linux, `getrusage(RUSAGE_SELF)` records benchmark-client/embedded user
and system CPU time plus voluntary and involuntary context switches over the
measurement phase. CPU utilization is reported relative to one logical core and
to all logical cores. `/proc/self/status` is sampled at 100 ms for RSS, peak
RSS, virtual memory, and thread count. The interval bounds observer overhead.
For an external process, `--server-pid` samples `/proc/<pid>/status` separately
and derives server user/system CPU from `/proc/<pid>/stat`. Server CPU, RSS,
thread count, and context switches have their own `server_process` object; an
unreadable or exited PID remains explicitly unavailable. External tools such as
`pidstat`, `perf stat -p`, or eBPF remain useful for higher-resolution analysis.
Client and server metrics are never mixed.

RSS is not database memory. The report separately includes deterministic logical
database accounting, eviction-policy metadata, and WAL pending-buffer bytes when
the selected component exposes them. Allocator retention, page cache, and OS
reclamation make RSS differ from logical charges. Unavailable process fields are
JSON `null`.

Embedded reports also preserve bounded thread-pool worker count, queue capacity, peak
queue depth, submitted/completed/failed/rejected tasks, total queue latency, and
worker utilization. Queue latency comes from the production pool instrumentation and
is distinct from total request latency.

Optional `--lock-instrumentation true` records deltas of existing storage
failed-try-lock probes. These are approximate contended acquisition events, not
wait or hold durations. `StoreOptions::lock_contention_instrumentation` is false
by default; the disabled path takes the normal blocking lock without a try-lock
probe or counter update. The controller enables it only for requested runs, and
the dedicated storage microbenchmark opts in explicitly. Instrumentation adds no
new global metric lock. For wait/hold time and kernel lock behavior, use native
Linux tooling around the recorded command, for example:

```bash
perf lock record -- ./build-release/memkv_benchmark ...
perf lock report
perf stat -e context-switches,cpu-migrations,page-faults ./build-release/memkv_benchmark ...
```

## Persistence, snapshot, and eviction methodology

WAL and snapshot scenarios use real filesystem paths under a unique run/repeat
directory. A caller-supplied `--data-directory` is retained; automatically
created temporary directories are removed after the store closes. Setup writes
are outside replay/snapshot timing. WAL policies are `always`, `every-n` (64 in
the standard scenario), and `every-ms` (100 ms). `always` uses the production
synchronization path; no claim of physical media durability is made beyond the
filesystem API contract.

Snapshot creation times `trigger_snapshot()` after dataset setup. Restore closes
the store and times a new `PersistentStore::open`, which includes snapshot load
and any WAL replay. Verification may compare restored record count. The existing
snapshot feature benchmark additionally measures foreground traffic before,
during, and after capture.

Eviction runs use ordinary storage admission. Configure a memory limit smaller
than the working set and choose LRU or LFU. The result records logical memory,
policy metadata, failed writes, latency, and existing eviction diagnostics. Use
identical workload/seed/memory limits when comparing none/LRU/LFU, and do not
compare configurations with different admission semantics as though equivalent.

## Verification

`--verify true` enables a deterministic reference model and serializes model
updates around the measured operation. Direct and embedded runs verify SET with
an immediate GET, DELETE absence, GET values, TTL state, response IDs, and
response status. External mode validates every response and GET value against
the reference model after deterministic server preload; SET and DELETE are
confirmed by validated server responses because external storage cannot be
inspected directly. Verification deliberately affects performance and is
reported as verified.
Any validation mismatch is counted as a validation error, makes the repetition
incomplete, makes the overall run invalid, and produces exit status 1.

## Output formats and atomic publication

JSON is the full-fidelity format and conforms to
`benchmarks/result_schema.json`. It includes schema version 2, units,
environment, complete configuration, seed, every repetition, per-operation
latency, error categories, warnings, aggregate statistics, and the reproduction
command. Missing metrics are `null`.

CSV is a repetition summary for plotting. It cannot represent all nested error
or environment details; retain JSON for auditability.

`--output` and `--report` write to a same-directory temporary file and rename it
into place. Existing files are rejected unless `--overwrite true`. Publication
errors return non-zero. The Markdown report references the raw result and uses
only the current in-memory measured result.

```mermaid
flowchart TD
    R["Measured result"] --> J["Serialize JSON/CSV"]
    R --> MD["Generate Markdown"]
    J --> TJ["Write sibling temporary"]
    MD --> TM["Write sibling temporary"]
    TJ --> AJ["Atomic rename"]
    TM --> AM["Atomic rename"]
```

## Scalability and connection procedures

Run the same command and seed while sweeping `--clients` through
`1,2,4,8,16,32,64` and worker counts appropriate to the host. Preserve every
JSON file. Saturation is the first region where throughput stops increasing
materially while P95/P99, error rate, queueing, or contention rises. The tool
does not label a saturation point from one sample.

Persistent connection and connection-churn measurements use external mode with
`--connection-reuse true` and `false` respectively. Keep clients below file
descriptor and ephemeral-port limits. Many idle/slow-client capacity remains a
network-specific scenario and should accompany the bounded-output integration
tests rather than being inferred from a storage-only run.

## Standard procedure

1. Use an idle, thermally stable native Linux host.
2. Build Release with sanitizers off.
3. Record CPU governor, NUMA placement, container/VM status, filesystem, storage
   device, and cache policy outside the tool when they are not detectable.
4. Use a clean, dedicated data directory for persistence cases.
5. Fix dataset, mix, sizes, client/worker count, persistence, memory, and seed.
6. Warm up, then measure; never include preload time.
7. Use at least three repetitions for comparisons.
8. Save raw JSON and the generated Markdown report.
9. Compare only compatible environment/configuration records.
10. Investigate errors or incomplete repetitions rather than discarding them.

Release build and deterministic tests:

```bash
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DMEMKV_ENABLE_TSAN=OFF
cmake --build build-release --parallel
ctest --test-dir build-release --output-on-failure
```

Verified single-client storage microbenchmark:

```bash
./build-release/memkv_benchmark \
  --mode microbenchmark --benchmark storage_mixed \
  --clients 1 --workers 1 --operations 100000 --warmup-ms 1000 \
  --keys 10000 --key-size 16 --value-size 64 \
  --get-percent 50 --set-percent 40 --delete-percent 10 --ttl-percent 0 \
  --distribution uniform --seed 1296388937 --verify true \
  --output results/verified.json --report results/verified.md
```

Multi-client embedded protocol/thread-pool/storage run:

```bash
./build-release/memkv_benchmark \
  --mode embedded --benchmark storage_mixed \
  --clients 16 --workers 8 --duration-ms 30000 --warmup-ms 5000 \
  --keys 100000 --key-size 24 --value-size 256 \
  --get-percent 95 --set-percent 4 --delete-percent 1 --ttl-percent 0 \
  --distribution zipfian --zipfian-skew 0.99 --seed 1296388937 \
  --lock-instrumentation true --repetitions 3 \
  --output results/embedded-16.json --report results/embedded-16.md
```

Open-loop overload probe:

```bash
./build-release/memkv_benchmark \
  --mode embedded --benchmark storage_get --clients 16 --workers 4 \
  --duration-ms 30000 --warmup-ms 5000 --keys 100000 \
  --key-size 24 --value-size 64 --arrival open-loop --rate-limit 200000 \
  --seed 1296388937 --output results/open-loop.json
```

WAL append and snapshot restore:

```bash
./build-release/memkv_benchmark \
  --mode microbenchmark --benchmark wal_append --operations 100000 \
  --keys 10000 --value-size 256 --persistence wal --wal-flush always \
  --data-directory /var/tmp/memkv-bench --seed 1296388937 \
  --output results/wal-always.json

./build-release/memkv_benchmark \
  --mode microbenchmark --benchmark snapshot_restore --operations 1 \
  --keys 100000 --value-size 256 --snapshot-enabled true \
  --data-directory /var/tmp/memkv-bench --seed 1296388937 \
  --verify true --output results/snapshot-restore.json
```

## Known limitations and noise sources

- Native Linux is required for production-representative network, `/proc`, WAL,
  snapshot, `getrusage`, and filesystem results.
- The production server completes storage protocol responses synchronously on
  one reactor thread; embedded mode intentionally omits the epoll reactor.
- The server preserves pipelined response order, but the benchmark's external
  client currently restricts pipeline depth to one.
- Histogram percentiles are bounded-memory approximations; exact extrema and
  moments are retained.
- Storage lock instrumentation counts contention events, not wait/hold time.
- The monitor does not guess CPU governor, thermal throttling, storage type,
  filesystem-cache warmth, NUMA effects, or container/virtual-machine overhead.
- RSS includes allocator and OS effects and must not be presented as exact
  database memory.
- Verification serializes its reference model and is not a maximum-throughput
  configuration.
- Very short runs amplify clock, startup, scheduler, and monitor noise. Use
  sufficient duration/sample count for tail percentiles.

