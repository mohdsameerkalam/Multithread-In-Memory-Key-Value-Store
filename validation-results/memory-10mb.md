# MemKV benchmark report

Status: **invalid or incomplete**  
Run ID: `1787265701243617`  
Raw results: `validation-results/memory-10mb.json`

## Executive summary

This report contains only measurements recorded by the benchmark run. Unavailable metrics are shown as unavailable; no values were inferred.

## Environment

- Timestamp: 2026-08-20T22:41:41Z
- Git: 06097f35a474 (dirty)
- Build: Release
- Compiler: GNU 13.3.0
- Compiler flags: -O3 -DNDEBUG
- LTO: disabled
- Sanitizers: none
- OS/kernel: Linux / 6.6.87.2-microsoft-standard-WSL2
- CPU: unavailable
- Logical CPUs: 12
- Physical cores: unavailable
- Total memory bytes: 3771944960
- Filesystem: linux-f_type:0x1021997
- Storage device: unavailable
- Open-file limit: 10240

## Methodology and workload

- Classification: embedded pipeline
- Mode: embedded
- Arrival model: closed_loop
- Distribution: zipfian
- Clients/workers: 8 / 8
- Run limit: operations
- Operations/duration: 100000 / 0 ms
- Warm-up: 250 ms (excluded)
- Key space/key bytes/value bytes: 20000 / 16 / 1024
- GET/SET/DELETE/TTL percent: 20 / 70 / 10 / 0
- Persistence/WAL/snapshot: memory_only / always / 0
- Seed: 1296388937

Latency uses `steady_clock`. Client histograms are merged before percentiles. P99.9 is omitted below 1,000 samples. Closed-loop results are not corrected for coordinated omission.

## Throughput and latency

| Repetition | Complete | Success | Failure | ops/s | P50 us | P95 us | P99 us |
|---:|:---:|---:|---:|---:|---:|---:|---:|
|0|no|99985|15|3826.260|174.079|282.623|2555.903|

## Scalability

This result contains the measured client count 8. A saturation point requires compatible result files from a client-count sweep; none is inferred from this single configuration.

## CPU, memory, and lock contention

| Repetition | Client CPU % core | Server CPU % core | Peak RSS bytes | Logical DB bytes | Shared contention | Exclusive contention |
|---:|---:|---:|---:|---:|---:|---:|
|0|82.839|unavailable|48234496|10485147|unavailable|unavailable|

Process RSS is an OS/allocator observation and is distinct from deterministic logical database accounting. Contention counts are approximate failed try-lock probes; wait and hold time require external `perf lock`/eBPF profiling.

## Persistence, snapshot, and eviction

Scenario-specific measurements are present only when the selected benchmark exercised those systems. Missing measurements are not treated as zero.

## Errors and anomalies

None recorded.
- Repetition 0 errors (connection/timeout/protocol/validation/server/internal): 0/0/0/15/0/0
- Repetition 0: closed-loop latency is uncorrected for coordinated omission
- Repetition 0: embedded mode includes codec, worker scheduling, and storage but not the epoll TCP reactor

## Limitations

Embedded mode does not include the production epoll reactor because the current Milestone 2 server is a raw-byte sink without response output. External mode is the full TCP protocol path and fails explicitly against an incompatible server. Storage device type, CPU governor, NUMA placement, filesystem cache warmth, and thermal throttling are not inferred.

## Reproduction

```text
./build-resume-release/memkv_benchmark --mode embedded --benchmark eviction --clients 8 --workers 8 --operations 100000 --warmup-ms 250 --keys 20000 --key-size 16 --value-size 1024 --get-percent 20 --set-percent 70 --delete-percent 10 --ttl-percent 0 --distribution zipfian --seed 1296388937 --verify true --memory-limit 10485760 --eviction lru --output validation-results/memory-10mb.json --report validation-results/memory-10mb.md --overwrite true
```
