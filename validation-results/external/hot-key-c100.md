# MemKV benchmark report

Status: **valid**  
Run ID: `1787266632808846`  
Raw results: `validation-results/external/hot-key-c100.json`

## Executive summary

This report contains only measurements recorded by the benchmark run. Unavailable metrics are shown as unavailable; no values were inferred.

## Environment

- Timestamp: 2026-08-20T22:57:12Z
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

- Classification: end-to-end
- Mode: external
- Arrival model: closed_loop
- Distribution: hot_set
- Clients/workers: 100 / 100
- Run limit: operations
- Operations/duration: 5000 / 0 ms
- Warm-up: 250 ms (excluded)
- Key space/key bytes/value bytes: 1000 / 16 / 128
- GET/SET/DELETE/TTL percent: 80 / 15 / 5 / 0
- Persistence/WAL/snapshot: memory_only / always / 0
- Seed: 1296388937

Latency uses `steady_clock`. Client histograms are merged before percentiles. P99.9 is omitted below 1,000 samples. Closed-loop results are not corrected for coordinated omission.

## Throughput and latency

| Repetition | Complete | Success | Failure | ops/s | P50 us | P95 us | P99 us |
|---:|:---:|---:|---:|---:|---:|---:|---:|
|0|yes|5000|0|953.504|247.807|4915.199|2382364.671|

## Scalability

This result contains the measured client count 100. A saturation point requires compatible result files from a client-count sweep; none is inferred from this single configuration.

## CPU, memory, and lock contention

| Repetition | Client CPU % core | Server CPU % core | Peak RSS bytes | Logical DB bytes | Shared contention | Exclusive contention |
|---:|---:|---:|---:|---:|---:|---:|
|0|19.208|18.498|23166976|278784|unavailable|unavailable|

Process RSS is an OS/allocator observation and is distinct from deterministic logical database accounting. Contention counts are approximate failed try-lock probes; wait and hold time require external `perf lock`/eBPF profiling.

## Persistence, snapshot, and eviction

Scenario-specific measurements are present only when the selected benchmark exercised those systems. Missing measurements are not treated as zero.

## Errors and anomalies

None recorded.
- Repetition 0: closed-loop latency is uncorrected for coordinated omission

## Limitations

Embedded mode does not include the production epoll reactor because the current Milestone 2 server is a raw-byte sink without response output. External mode is the full TCP protocol path and fails explicitly against an incompatible server. Storage device type, CPU governor, NUMA placement, filesystem cache warmth, and thermal throttling are not inferred.

## Reproduction

```text
build-resume-release/memkv_benchmark --mode external --benchmark storage_mixed --host 127.0.0.1 --port 6397 --server-pid 418 --clients 100 --workers 100 --operations 5000 --warmup-ms 250 --cooldown-ms 0 --repetitions 1 --keys 1000 --key-size 16 --value-size 128 --get-percent 80 --set-percent 15 --delete-percent 5 --ttl-percent 0 --distribution hot-set --seed 1296388937 --pipeline-depth 1 --connection-reuse true --timeout-ms 5000 --verify true --output validation-results/external/hot-key-c100.json --format json --report validation-results/external/hot-key-c100.md --overwrite true --hot-set-percent 1 --hot-set-access-percent 95
```
