# MemKV

MemKV is a Linux-native, C++20 in-memory key-value database built to explore
the engineering constraints behind a real storage service: concurrent access,
bounded memory, deterministic recovery, non-blocking networking, and measurable
performance.

It is an end-to-end system, not just a container wrapper. A client can pipeline
binary commands over TCP; the server incrementally parses them, executes them
against the sharded storage engine, persists mutations through the WAL, and
returns ordered responses through bounded non-blocking output buffers.

## Engineering highlights

- Custom bucket-group hash table with fingerprints, tombstones, resizing, and
  probe/load-factor diagnostics.
- Sharded `std::shared_mutex` storage supporting binary-safe GET/SET/DELETE,
  MGET/MSET, INCR/DECR, CAS, versions, and concurrent readers/writers.
- TTL with lazy expiration plus an actively scheduled timing wheel and joined
  worker pool.
- Checksummed, segmented WAL with configurable flush policies, rotation,
  bounded pending bytes, tail repair, and deterministic replay.
- Point-in-time snapshots with atomic rename, file and directory sync,
  snapshot-plus-WAL recovery, and fault injection.
- Checked logical memory accounting, hard limits, low-watermark reclamation,
  no-eviction/LRU/LFU policies, LFU aging, and durable compound eviction records.
- Linux `epoll`/`eventfd` TCP server with incremental framing, pipelining,
  per-connection session ownership, partial-write handling, and bounded output.
- Deterministic correctness, stress, recovery, network, and concurrency tests;
  ASan, UBSan, and TSan build modes; reproducible JSON/CSV benchmark reports.

## Architecture

```mermaid
flowchart LR
    C["TCP clients"] --> E["epoll reactor"]
    E --> P["Incremental protocol sessions"]
    P --> D["Storage command dispatcher"]
    D --> S["Sharded KV store"]
    S --> T["TTL timing wheel"]
    S --> M["Accounting + LRU/LFU"]
    S --> W["Segmented WAL"]
    S --> Q["Snapshot manager"]
    W --> R["Deterministic recovery"]
    Q --> R
    D --> E
```

The storage engine is authoritative. Eviction metadata is advisory and every
candidate is revalidated by copied key and object version. Mutations that need
eviction encode victim deletes and the incoming put in one WAL record, so replay
never recomputes an eviction decision.

## Build and test

MemKV requires native Linux or WSL2 because the server uses `epoll`, `eventfd`,
and `accept4`.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Equivalent checked-in presets are available as `cmake --preset debug`,
`cmake --build --preset debug`, and `ctest --preset debug`.

Equivalent checked-in presets are available as `cmake --preset debug`,
`cmake --build --preset debug`, and `ctest --preset debug`.

Sanitizer builds are first-class CMake configurations:

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMEMKV_ENABLE_ASAN=ON -DMEMKV_ENABLE_UBSAN=ON
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer (configure separately)
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMEMKV_ENABLE_TSAN=ON
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure
```

## Run the server

```bash
./build/memkv_server --data-dir ./data
```

The data directory contains the WAL and, when enabled, snapshot files. Send
SIGINT or SIGTERM for an ordered shutdown: stop accepting work, close protocol
sessions, finish snapshot behavior, flush/close the WAL, and join background
threads.

An optional configuration file controls logging, listening, snapshots, memory
limits, eviction, low-watermark behavior, LFU decay, and recovery policy:

```ini
log_level=info
listen_port=6379
max_connections=4096
memory_limit_enabled=true
maximum_memory_bytes=1073741824
eviction_policy=lru
eviction_batch_size=32
maximum_candidate_retries=512
low_watermark_percent=95
memory_accounting_validation=false
snapshot_enabled=true
snapshot_file_path=state.snap
snapshot_temporary_path=state.tmp
snapshot_interval_ms=300000
snapshot_on_shutdown=true
```

```bash
./build/memkv_server --config memkv.conf --data-dir ./data
```

The versioned binary wire format and every command/result payload are documented
in [docs/protocol.md](docs/protocol.md).

## Benchmarks

The main benchmark controller separates setup, warm-up, and measurement; uses
repeatable seeds; records environment/build metadata; merges bounded latency
histograms correctly; and can atomically publish JSON, CSV, and Markdown.

```bash
./build/memkv_benchmark --list

./build/memkv_benchmark \
  --mode embedded --benchmark storage_mixed \
  --clients 8 --workers 4 --operations 100000 --warmup-ms 1000 \
  --keys 10000 --key-size 16 --value-size 128 \
  --get-percent 80 --set-percent 15 --delete-percent 5 --ttl-percent 0 \
  --distribution zipfian --seed 1296388937 --verify true \
  --output results/run.json --report results/run.md
```

Focused executables cover storage, expiration, WAL, snapshots, and eviction.
No benchmark numbers are checked in or claimed without a recorded run.

## Repository guide

- [Architecture](docs/architecture.md)
- [Protocol and response payloads](docs/protocol.md)
- [Storage engine](docs/storage.md)
- [Concurrency and expiration](docs/milestone5_concurrency_expiration.md)
- [WAL and crash recovery](docs/milestone6_wal_crash_recovery.md)
- [Snapshot persistence](docs/milestone7_snapshot_persistence.md)
- [Memory management and eviction](docs/milestone8_memory_management.md)
- [Performance methodology](docs/milestone9_performance_engineering.md)
- [Interview and résumé guide](docs/interview_guide.md)

## Deliberate limitations

- Linux only; portability is outside the project’s systems-learning goal.
- Command execution is currently synchronous on the single reactor thread.
  Storage is thread-safe and the benchmark harness exercises worker concurrency,
  but a production multi-reactor request/response queue is future scaling work.
- Runtime replacement of the memory limit or eviction policy is unsupported.
- Logical memory accounting is deterministic and portable, not process RSS.
- WAL segment reclamation after snapshots is not yet implemented.

These boundaries are documented rather than hidden; each has a clear extension
path and avoids overstating the guarantees demonstrated by the code.
