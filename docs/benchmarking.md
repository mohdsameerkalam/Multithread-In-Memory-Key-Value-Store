# Benchmarking

## Purpose

This document defines the benchmark strategy, required metrics, datasets, stress methodology, result format, and performance target policy.

No performance number should be claimed in documentation or on a resume until it has been measured on documented hardware using reproducible commands.

See also:

- [Architecture](architecture.md)
- [Roadmap](roadmap.md)
- [Thread Model](thread_model.md)
- [Networking](networking.md)
- [Storage](storage.md)
- [Persistence](persistence.md)

## Benchmark Philosophy

Every major feature must answer:

- How fast is it?
- How much memory does it use?
- How does it behave under contention?
- How does it fail?
- How does it recover?
- How do we know?

A feature is complete only when it includes:

- Unit tests.
- Integration tests.
- Benchmark or stress test.
- Metrics.
- Documentation.

## Result Policy

Documentation may define targets and methodology.

Documentation must not claim achieved numbers until measured.

Acceptable wording:

```text
Target: sustain high pipelined GET throughput with bounded P99 latency.
Measured: to be filled after benchmark run.
```

Unacceptable wording before measurement:

```text
Achieves 5M ops/sec.
```

## Benchmark Environment Metadata

Every benchmark report must include:

- Git commit.
- Build type.
- Compiler and version.
- Compiler flags.
- CPU model.
- Physical cores.
- Logical cores.
- RAM.
- Storage device.
- Linux kernel version.
- Filesystem.
- Server configuration.
- Client configuration.
- Dataset.
- Workload.
- Duration.
- Warmup duration.

## Standard Output Format

Benchmarks should emit machine-readable JSON and optionally CSV.

Example schema:

```json
{
  "benchmark": "mixed_rw",
  "git_commit": null,
  "build_type": "Release",
  "environment": {
    "cpu": null,
    "memory_gb": null,
    "kernel": null
  },
  "config": {
    "clients": 64,
    "pipeline_depth": 16,
    "read_ratio": 0.8,
    "value_size": 256,
    "distribution": "zipfian"
  },
  "results": {
    "throughput_ops_sec": null,
    "latency_p50_us": null,
    "latency_p95_us": null,
    "latency_p99_us": null,
    "latency_p999_us": null,
    "memory_bytes": null,
    "errors": 0
  }
}
```

Fields may remain `null` in templates, but measured reports must contain actual values.

## Standard Workload Dimensions

Benchmarks should vary:

```text
Clients: 1, 8, 64, 256
Pipeline depth: 1, 16, 64
Read/write mix: 100/0, 95/5, 80/20, 50/50, 0/100
Distribution: uniform, Zipfian, hotspot
Value size: 64B, 256B, 1KB, 16KB
Persistence: off, WAL append, group commit, always sync
Workers: 1, 2, 4, 8
Shards: 16, 64, 256
```

The full matrix is large. Milestone benchmarks may use a smaller subset. Final reports should clearly state which subset was run.

## Datasets

### Small

```text
keys: 100K
key size: 16B
value size: 64B
```

### Medium

```text
keys: 1M
key size: 32B
value size: 128B
```

### Large

```text
keys: 10M if memory allows
key size: 32B
value size: 256B
```

### Large Value

```text
keys: 100K
value size: 4KB to 64KB
```

### TTL

```text
100K keys expiring uniformly over 60 seconds
1M keys expiring uniformly over 10 minutes
expiration storm: many keys expire at same timestamp
```

### Eviction

```text
working set larger than memory limit
80/20 hot-cold distribution
sequential scan
Zipfian access distribution
```

## Module KPIs

### Networking

KPIs:

- Requests/sec.
- P50/P95/P99/P99.9 latency.
- Concurrent clients.
- Connection setup latency.
- Bytes/sec.
- Syscalls/request.
- Backpressure activations.

Benchmarks:

- Single-client round trip.
- Many-client GET.
- Pipelined GET.
- Mixed GET/SET.
- Connection churn.
- Slow client.

### Thread Model

KPIs:

- Queue wait time.
- Worker utilization.
- Worker idle time.
- Work queue depth.
- Throughput scaling.
- Response ordering delay.
- WAL wait time.

Benchmarks:

- Worker scaling.
- Hot-key workload.
- Uniform workload.
- Mixed workload.

### Storage

KPIs:

- GET latency.
- SET latency.
- DELETE latency.
- CAS latency.
- Probe length.
- Load factor.
- Memory overhead per key.
- Cache hit ratio where applicable.

Benchmarks:

- Point lookup.
- Insert/update.
- Delete churn.
- CAS contention.
- Hash table load factor sweep.

### Memory Engine

KPIs:

- Allocation latency.
- Free latency.
- Active bytes.
- Allocated bytes.
- Fragmentation ratio.
- Size-class utilization.
- Peak RSS.

Benchmarks:

- Allocation microbenchmark.
- SET churn.
- Variable-size values.
- Large value workload.

### Persistence

KPIs:

- WAL append throughput.
- WAL sync latency.
- Group commit batch size.
- Replay throughput.
- Snapshot duration.
- Recovery time.
- Foreground latency impact.

Benchmarks:

- SET with persistence modes.
- WAL replay.
- Snapshot under load.
- Recovery from snapshot plus WAL.

### TTL

KPIs:

- Expiration drift.
- Active cleanup rate.
- Lazy expiration count.
- CPU overhead.
- Expired memory retained.

Benchmarks:

- Uniform TTL.
- Random TTL.
- Expiration storm.
- Mixed TTL/non-TTL.

### Eviction

KPIs:

- Hit rate.
- Eviction latency.
- Evictions/sec.
- Memory bound accuracy.
- Metadata overhead.

Benchmarks:

- Random versus sampled LRU.
- Zipfian workload.
- Hot/cold workload.
- Sequential scan workload.

### Observability

KPIs:

- Metrics overhead.
- Logging overhead.
- Slow query log overhead.
- Export latency.
- Dropped log count.

Benchmarks:

- Metrics enabled versus disabled.
- Slow log enabled versus disabled.
- Metrics scrape during load.

## Stress Testing

Stress tests are long-running or adversarial tests designed to expose failures, not just measure throughput.

Required stress tests:

- Many clients.
- Slow clients.
- Malformed frames.
- Oversized frames.
- Insert/delete churn.
- Hot-key contention.
- Expiration storm.
- Memory pressure.
- Process restart after writes.
- WAL corruption.
- Snapshot interruption.
- Shutdown under load.

Each stress test should define:

- Duration.
- Workload.
- Success criteria.
- Metrics to inspect.
- Expected failure behavior, if any.

## Benchmark Reports

Final reports should be written to:

```text
reports/latest/summary.md
reports/latest/results.json
reports/latest/latency.csv
reports/latest/environment.txt
```

The summary should include:

- What was tested.
- Hardware.
- Configuration.
- Results.
- Bottlenecks found.
- Flamegraph or profiling notes if available.
- Known limitations.

## Resume Metrics

Resume claims should use this template only after measurement:

```text
Built a C++20 Linux in-memory key-value database with epoll networking,
worker-owned shards, custom hash table, size-class allocator, WAL,
snapshot recovery, TTL expiration, bounded-memory eviction, and a
reproducible benchmark suite.
```

Measured version:

```text
Measured [throughput] ops/sec and [P99 latency] on [hardware/config],
with [WAL replay rate], [snapshot recovery time], and [memory overhead/key].
```


## Milestone 4 storage harness

`memkv_storage_benchmark` implements measured GET, SET, mixed GET/SET, and
concurrent-scaling workloads. It reports throughput, P50/P95/P99 latency,
engine-estimated memory, errors, and shard-lock contention as JSON. It includes
an explicit warmup and accepts dataset size, value size, thread count, shard
count, and read ratio. See [the Milestone 4 storage design](storage_milestone4.md)
for reproducible commands. No measured result is committed or claimed.

## Milestone 6 WAL harness

memkv_wal_benchmark provides measured wal_write_throughput, ecovery_speed,
lush_latency, and eplay_throughput workloads. It emits JSON and accepts
operation count, value size, flush group size, and WAL directory. No measured
result is committed or claimed. See [the Milestone 6 design](milestone6_wal_crash_recovery.md).

## Milestone 7 snapshot harness

`memkv_snapshot_benchmark` implements measured `snapshot_time`, `restore_time`,
and `runtime_impact` workloads. It separates dataset setup from measured
snapshot/restore intervals and reports snapshot/restore wall time, process CPU
time, before/during/after foreground throughput, P50/P95/P99 latency during a
snapshot, published bytes, estimated capture memory, snapshot records restored,
and WAL tail records replayed. Dataset keys, value size, TTL percentage, WAL
tail size, and operation count are repeatable command-line inputs. Environment
metadata includes compiler/build, kernel, and logical concurrency. No measured
number is committed or claimed.

## Milestone 9 benchmark controller

The standalone `memkv_benchmark` controller implements the reproducible phase,
load-generation, statistics, monitoring, reporting, verification, and failure
policy for Milestone 9. JSON schema version 2 preserves per-operation and
per-repetition data with explicit units and `null` unavailable metrics. It
separates direct microbenchmarks, embedded protocol/thread-pool/storage runs,
and external TCP runs. See
[Milestone 9: Performance Engineering](milestone9_performance_engineering.md)
for architecture, coordinated-omission policy, commands, diagrams, and known
limitations. No measured performance claim is committed here.
