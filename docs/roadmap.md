# Roadmap

## Purpose

This roadmap breaks the database into small milestones. Each milestone should take about 2-5 days and leave the repository in a working, compilable state.

Every milestone must include:

- Features to implement.
- Public interfaces.
- Unit tests.
- Integration tests.
- Benchmark plan.
- Expected outputs.
- Documentation updates.

See [Architecture](architecture.md) for the finalized design and [Benchmarking](benchmarking.md) for measurement requirements.

## Milestone 1: Project Foundation

Duration: 2-3 days.

### Features

- CMake project structure.
- Server, tests, and benchmark targets.
- Basic configuration loading.
- Structured logging.
- Common status/result types.
- Build metadata.

### Public Interfaces

- `Config`: load and query configuration.
- `Logger`: structured log methods.
- `Status` / `Result`: common success/error transport.

### Unit Tests

- Config defaults.
- Invalid config handling.
- Logger initialization.
- Status/result behavior.

### Integration Tests

- Server starts and exits cleanly.
- Invalid config prevents startup.
- Version command prints build metadata.

### Benchmark Plan

- Add benchmark binary skeleton.
- Define JSON benchmark output schema.

### Expected Outputs

- Server binary builds.
- Test binary runs.
- Benchmark binary lists available benchmarks.

### Documentation

- `README.md`
- `docs/build.md` if desired.
- Initial configuration notes.

## Milestone 2: In-Process Storage API

Duration: 3-4 days.

### Features

- In-process storage engine.
- `GET`
- `SET`
- `DELETE`
- `EXISTS`
- Byte-oriented values.

### Public Interfaces

- `KVStore`: get, set, erase, exists, size.

### Unit Tests

- Set/get.
- Overwrite.
- Delete existing key.
- Delete missing key.
- Exists.
- Large value.

### Integration Tests

- Command sequence against in-process store.
- Randomized operation sequence compared with a reference model.

### Benchmark Plan

- In-process GET.
- In-process SET.
- Mixed GET/SET.
- Datasets: 10K, 100K, 1M keys where feasible.

### Expected Outputs

- Storage tests pass.
- Benchmark emits throughput and latency fields.

### Documentation

- Update [Storage](storage.md).

## Milestone 3: Command Layer

Duration: 2-3 days.

### Features

- Command request/response model.
- Command executor.
- Error codes.
- Validation.
- Command registry.

### Public Interfaces

- `CommandRequest`
- `CommandResponse`
- `CommandExecutor`
- `CommandRegistry`

### Unit Tests

- Unknown command.
- Invalid command shape.
- Valid basic commands.
- Error response behavior.

### Integration Tests

- Execute command sequence through command executor.
- Compare final state against expected result.

### Benchmark Plan

- Storage direct path versus command executor path.
- Command dispatch latency.

### Expected Outputs

- Command executor can drive storage without networking.

### Documentation

- Command semantics.
- Error code catalog.

## Milestone 4: Binary Protocol Codec

Duration: 3-4 days.

### Features

- Binary request frame.
- Binary response frame.
- Request ID.
- Opcode.
- Flags.
- Body length validation.
- Pipelined frame decoding.
- Malformed frame handling.

### Public Interfaces

- `ProtocolDecoder`
- `ProtocolEncoder`
- `FrameHeader`
- `DecodeResult`

### Unit Tests

- Decode valid frames.
- Decode multiple frames.
- Reject bad magic.
- Reject unsupported version.
- Reject oversized frame.
- Reject truncated frame.
- Encode success and error responses.

### Integration Tests

- Encode request, decode, execute, encode response.
- Pipelined frame buffer test.

### Benchmark Plan

- Decode throughput.
- Encode throughput.
- Allocations per decode.
- Small and large frame sizes.

### Expected Outputs

- Protocol round-trip tests pass.
- Codec benchmark emits frames/sec and bytes/sec.

### Documentation

- Update [Networking](networking.md) protocol section.

## Milestone 5: Basic TCP Server

Duration: 2-3 days.

### Features

- TCP listener.
- Minimal connection handler.
- Protocol over socket.
- Command execution over network.
- Simple CLI or test client.

### Public Interfaces

- `TcpServer`
- `ConnectionHandler`

### Unit Tests

- Socket address parsing.
- Network config validation.

### Integration Tests

- Client sends `SET`.
- Client sends `GET`.
- Client sends malformed frame.
- Server survives disconnect.

### Benchmark Plan

- Single-client round-trip latency.
- Single-connection pipelining smoke test.

### Expected Outputs

- Client can set and get values over TCP.

### Documentation

- Update [Networking](networking.md).

## Milestone 6: epoll Event Loop

Duration: 4-5 days.

### Features

- Non-blocking sockets.
- `epoll` accept/read/write loop.
- Input buffers.
- Output buffers.
- Pipelining.
- Per-connection sequence numbers.
- Basic backpressure.

### Public Interfaces

- `EventLoop`
- `Connection`
- `ConnectionId`

### Unit Tests

- Buffer append/consume.
- Partial frame handling.
- Output ordering.
- Backpressure threshold behavior.

### Integration Tests

- Multiple clients.
- Pipelined requests.
- Partial writes.
- Abrupt disconnect.
- Slow reader behavior.

### Benchmark Plan

- Requests/sec with 1, 8, 64 clients.
- Pipeline depth 1, 16, 64.
- P50/P95/P99 latency.
- Bytes/sec.

### Expected Outputs

- Server handles concurrent clients with pipelining.
- Backpressure prevents unbounded buffers.

### Documentation

- Expand [Networking](networking.md).

## Milestone 7: Worker-Owned Shards

Duration: 4-5 days.

### Features

- Worker thread abstraction.
- Shard router.
- IO-to-worker queues.
- Worker-owned storage.
- Response queues back to IO.
- In-order per-connection response emission.
- Per-worker metrics.

### Public Interfaces

- `ShardRouter`
- `Worker`
- `WorkerRequest`
- `WorkerResponse`

### Unit Tests

- Deterministic key-to-shard mapping.
- Worker queue lifecycle.
- Response ordering.
- Worker shutdown drains or rejects pending tasks safely.

### Integration Tests

- Multi-client workload across workers.
- Pipelined requests routed to different workers.
- Responses preserve connection order.
- Shutdown under load.

### Benchmark Plan

- Throughput versus worker count.
- Queue wait time.
- Worker utilization.
- Uniform versus hot-key distribution.

### Expected Outputs

- Concurrent networked server using actor-style shard ownership.

### Documentation

- Update [Thread Model](thread_model.md).

## Milestone 8: Custom Bucketized Hash Table

Duration: 4-5 days.

### Features

- Bucket groups.
- Fingerprints/tags.
- Insert.
- Lookup.
- Delete.
- Load factor metrics.
- Probe length metrics.
- Initial resize behavior.

### Public Interfaces

- `HashTable`
- `HashTableStats`
- `ObjectRef`

### Unit Tests

- Insert/find/delete.
- Collision handling.
- Duplicate key overwrite.
- Resize correctness.
- Randomized comparison against reference model.

### Integration Tests

- Server passes all command tests using custom table.
- Large dataset load and verify.
- Random operation integration test.

### Benchmark Plan

- GET latency.
- SET latency.
- Probe length distribution.
- Load factor sweep.
- Compare against previous baseline.

### Expected Outputs

- Storage uses custom hash table.
- Benchmark report includes probe and load-factor metrics.

### Documentation

- Update [Storage](storage.md).

## Milestone 9: TTL and Expiration

Duration: 3-4 days.

### Features

- `EXPIRE`
- `TTL`
- Expiration timestamp in object metadata.
- Lazy expiration.
- Active expiration budget.
- Expiration metrics.

### Public Interfaces

- `ExpirationIndex`
- `TTLResult`
- `KVStore::expire`
- `KVStore::ttl`

### Unit Tests

- Expire existing key.
- Expire missing key.
- TTL for missing key.
- TTL for persistent key.
- Lazy expiration after deadline.
- Updating expiration.

### Integration Tests

- Network `EXPIRE`.
- Network `TTL`.
- Active expiration removes keys without reads.

### Benchmark Plan

- Expiration drift.
- Active cleanup overhead.
- Expiration storm.
- Mixed TTL/non-TTL workload.

### Expected Outputs

- Expired keys are removed lazily and actively.
- Metrics expose expiration behavior.

### Documentation

- Update [Storage](storage.md) expiration section.

## Milestone 10: Atomic Operations and CAS

Duration: 2-3 days.

### Features

- `INCR`
- `DECR`
- `CAS`
- Object version metadata.
- Numeric validation.

### Public Interfaces

- `KVStore::incr`
- `KVStore::cas`
- `CASResult`
- `NumericResult`

### Unit Tests

- Increment missing key.
- Increment numeric value.
- Reject non-numeric value.
- Decrement behavior.
- CAS success.
- CAS version mismatch.
- Version increments on mutation.

### Integration Tests

- Concurrent clients increment same key.
- CAS contention test.
- Pipelined atomic commands.

### Benchmark Plan

- INCR throughput.
- CAS success/failure latency.
- Hot-key contention.

### Expected Outputs

- Single-key atomic operations work under concurrent client load.

### Documentation

- Update command semantics.

## Milestone 11: Size-Class Memory Engine

Duration: 4-5 days.

### Features

- Size-class allocator.
- Object header pool.
- Key/value allocation through memory engine.
- Large-value fallback.
- Memory stats.
- Fragmentation estimate.
- Per-worker ownership.

### Public Interfaces

- `MemoryManager`
- `ObjectStore`
- `MemoryStats`
- `Allocation`

### Unit Tests

- Allocate/free per size class.
- Reuse freed blocks.
- Large allocation path.
- Stats correctness.
- Object create/update/destroy.

### Integration Tests

- Server storage uses memory engine.
- Insert/delete large dataset.
- Memory stats visible through diagnostics.

### Benchmark Plan

- Allocation latency.
- SET churn.
- Delete churn.
- Fragmentation ratio.
- RSS versus active bytes.

### Expected Outputs

- Storage objects are allocated through custom memory manager.
- Memory metrics are available.

### Documentation

- Update [Storage](storage.md) memory section.

## Milestone 12: Metrics and Slow Query Log

Duration: 3-4 days.

### Features

- Per-thread counters.
- Periodic aggregation.
- Latency histograms.
- Slow query log.
- Metrics dump command or endpoint.
- Benchmark result exporter.

### Public Interfaces

- `MetricsRegistry`
- `ThreadLocalMetrics`
- `SlowQueryLog`
- `Histogram`

### Unit Tests

- Counter aggregation.
- Histogram percentiles.
- Slow query threshold.
- Ring buffer behavior.

### Integration Tests

- Metrics increase after commands.
- Slow command appears in slow log.
- Metrics remain available under load.

### Benchmark Plan

- Workload with metrics enabled/disabled.
- Slow log overhead.
- Aggregation overhead.

### Expected Outputs

- Server reports core metrics.
- Benchmarks emit JSON/CSV.

### Documentation

- Update [Benchmarking](benchmarking.md).

## Milestone 13: WAL Persistence

Duration: 4-5 days.

### Features

- Global WAL writer.
- Sequence numbers.
- WAL record format.
- Checksums.
- Group commit.
- WAL replay.
- Truncated final record handling.

### Public Interfaces

- `WALWriter`
- `WALReader`
- `RecoveryManager`
- `WALRecord`

### Unit Tests

- Record serialization.
- Checksum validation.
- Sequence monotonicity.
- Truncated final record accepted.
- Middle corruption rejected.
- Replay reconstructs state.

### Integration Tests

- Write, stop, restart, verify.
- Replay mutation sequence.
- Simulated abrupt stop.

### Benchmark Plan

- SET without WAL.
- SET with WAL append.
- SET with group commit.
- WAL write throughput.
- WAL replay throughput.
- Sync latency distribution.

### Expected Outputs

- Server recovers committed mutations from WAL.

### Documentation

- Update [Persistence](persistence.md).

## Milestone 14: Snapshot and Manifest

Duration: 4-5 days.

### Features

- Snapshot file format.
- Snapshot writer.
- Snapshot reader.
- Manifest file.
- Atomic manifest update.
- Snapshot-plus-WAL recovery.

### Public Interfaces

- `SnapshotWriter`
- `SnapshotReader`
- `Manifest`
- `SnapshotMetadata`

### Unit Tests

- Snapshot serialization.
- Manifest update behavior.
- Snapshot checksum validation.
- Latest valid snapshot selection.

### Integration Tests

- Write data, snapshot, write more data, restart.
- Recover snapshot plus WAL tail.
- Corrupt snapshot handling.
- WAL truncation after valid snapshot.

### Benchmark Plan

- Snapshot duration.
- Snapshot size.
- Recovery time: WAL-only versus snapshot-plus-WAL.
- Foreground latency impact.

### Expected Outputs

- Server supports bounded recovery using snapshots.

### Documentation

- Update [Persistence](persistence.md).

## Milestone 15: Eviction and Memory Limits

Duration: 3-4 days.

### Features

- Memory limit config.
- No-eviction mode.
- Random eviction.
- Sampled LRU.
- Per-shard eviction metrics.
- Write rejection when memory cannot be freed.

### Public Interfaces

- `EvictionPolicy`
- `EvictionManager`
- `EvictionResult`

### Unit Tests

- Memory limit enforcement.
- Random victim selection.
- Sampled LRU candidate choice.
- Eviction updates hash table and memory stats.
- No-eviction write rejection.

### Integration Tests

- Load beyond memory limit.
- Verify memory bound.
- Verify evicted keys are not returned.
- TTL and eviction interaction.

### Benchmark Plan

- Hit rate under memory pressure.
- Eviction decision latency.
- Memory bound accuracy.
- Random versus sampled LRU.

### Expected Outputs

- Server can operate with bounded memory.

### Documentation

- Update [Storage](storage.md).

## Milestone 16: Batch Commands

Duration: 3-4 days.

### Features

- `MGET`
- `MSET`
- Cross-shard `MGET` coordinator.
- Single-shard atomic `MSET`.
- Rejection of unsupported atomic cross-shard `MSET`.

### Public Interfaces

- `BatchCoordinator`
- `KVStore::mget`
- `KVStore::mset`
- `BatchResponse`

### Unit Tests

- MGET all existing.
- MGET partial missing.
- MSET single shard.
- Reject cross-shard atomic MSET.
- Empty batch validation.
- Large batch validation.

### Integration Tests

- Network MGET.
- Network MSET.
- Cross-worker MGET response ordering.
- Pipelined batch commands.

### Benchmark Plan

- MGET latency by key count.
- MSET latency by item count.
- Cross-shard MGET overhead.
- Batch versus individual commands.

### Expected Outputs

- Batch commands work with documented atomicity.

### Documentation

- Update command semantics in [Architecture](architecture.md).

## Milestone 17: Hardening and Failure Behavior

Duration: 4-5 days.

### Features

- Graceful shutdown.
- Signal handling.
- Startup diagnostics.
- File descriptor limit checks.
- Network limit enforcement.
- Strict recovery errors.
- Slow client behavior.

### Public Interfaces

- `ServerLifecycle`
- `LimitManager`
- `ShutdownMode`

### Unit Tests

- Limit validation.
- Oversized frame rejection.
- Output buffer limit policy.
- Shutdown state transitions.

### Integration Tests

- Slow client.
- Malformed client.
- Many connections.
- Shutdown under write load.
- Restart after unclean stop.
- Corrupt WAL middle record fails recovery.

### Benchmark Plan

- Throughput under connection limit.
- Slow client memory usage.
- Shutdown duration under load.
- Recovery failure detection time.

### Expected Outputs

- Server has predictable overload and failure behavior.

### Documentation

- Operations and failure behavior updates.

## Milestone 18: Benchmark Suite and Report

Duration: 4-5 days.

### Features

- Workload generator.
- Benchmark config files.
- JSON/CSV report writer.
- Latency histogram export.
- Standard benchmark matrix.
- Reproducibility metadata.

### Public Interfaces

- `BenchmarkRunner`
- `WorkloadGenerator`
- `BenchmarkResult`

### Unit Tests

- Workload distribution correctness.
- Histogram calculation.
- JSON report schema.
- Benchmark config parsing.

### Integration Tests

- End-to-end benchmark against local server.
- Benchmark fails cleanly if server unavailable.
- Report files are generated.

### Benchmark Plan

Run the standard benchmark matrix from [Benchmarking](benchmarking.md).

### Expected Outputs

- `reports/latest/summary.md`
- `reports/latest/results.json`
- `reports/latest/latency.csv`
- `reports/latest/environment.txt`

### Documentation

- Measured benchmark report.

## Milestone 19: Final Documentation and Interview Polish

Duration: 3-5 days.

### Features

- Final README.
- Architecture diagrams.
- Known limitations.
- Future roadmap.
- Demo scripts.
- Resume metrics section.

### Public Interfaces

No new runtime interfaces.

### Unit Tests

- All existing tests must pass.

### Integration Tests

- Full smoke test.
- Persistence recovery demo.
- TTL demo.
- Eviction demo.
- Benchmark demo.

### Benchmark Plan

- Run final benchmark matrix.
- Publish measured results only.

### Expected Outputs

- Portfolio-ready repository.
- Reproducible benchmark report.
- Clear implementation and design documentation.

### Documentation

- Finalize all docs.

## Project Board

### Backlog

| Task | Labels |
|---|---|
| Replication design notes | future, distributed-systems |
| Consistent hashing design notes | future, distributed-systems |
| Transactions design notes | future, storage |
| Pub/Sub design notes | future, networking |
| Bloom filter module design | future, data-structures |
| Sorted set design | future, data-structures |
| RESP compatibility adapter | future, protocol |
| NUMA-aware shard placement | future, performance |

### Active Milestones

| Milestone | Status | Primary Area |
|---|---|---|
| 1. Project Foundation | Complete | build |
| 2. In-Process Storage API | Todo | storage |
| 3. Command Layer | Todo | commands |
| 4. Binary Protocol Codec | Todo | protocol |
| 5. Basic TCP Server | Todo | networking |
| 6. epoll Event Loop | Todo | networking |
| 7. Worker-Owned Shards | Todo | concurrency |
| 8. Custom Bucketized Hash Table | Todo | storage |
| 9. TTL and Expiration | Todo | storage |
| 10. Atomic Operations and CAS | Todo | commands |
| 11. Size-Class Memory Engine | Todo | memory |
| 12. Metrics and Slow Query Log | Todo | observability |
| 13. WAL Persistence | Todo | persistence |
| 14. Snapshot and Manifest | Todo | persistence |
| 15. Eviction and Memory Limits | Todo | memory |
| 16. Batch Commands | Todo | commands |
| 17. Hardening and Failure Behavior | Todo | reliability |
| 18. Benchmark Suite and Report | Todo | benchmark |
| 19. Final Documentation and Polish | Todo | docs |

