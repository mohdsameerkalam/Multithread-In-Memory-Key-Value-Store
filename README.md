# MemKV

> ⚠️ This project is a work in progress. Some features are incomplete and the API may still change.

MemKV is a Linux-only C++20 in-memory key-value database built in incremental,
production-quality milestones. The current implementation contains:

- Project foundation: typed configuration, structured logging, error transport,
  build metadata, tests, and benchmark schema.
- Networking: non-blocking TCP, a single-threaded `epoll` reactor, bounded
  connection ownership, and graceful shutdown.
- Protocol: incremental binary request parsing, pipelining, binary-safe command
  values, validation, dispatch, typed errors, and response serialization.
- Concurrent storage: sharded reader/writer locking, a custom bucket-group hash
  table, versioned values, atomic numeric/CAS operations, batches, tests, stress
  workloads, and a measured benchmark harness.
- Concurrency and expiration: a fixed worker pool, bounded task queue,
  condition-variable scheduler, hashed timing wheel, TTL/EXPIRE commands, lazy
  and active expiration, metrics, race tests, and benchmark scaffolding.
- WAL persistence and crash recovery: versioned binary records, checksums,
  bounded buffered writes, Always/N/T flush policies, log rotation, strict replay,
  tail-corruption handling, exact version/TTL recovery, tests, and benchmarks.

The protocol recognizes `PING`, `GET`, `SET`, `DELETE`, `EXISTS`, `EXPIRE`, `TTL`, `MGET`,
`MSET`, `INCR`, and `DECR`. `PING` returns `PONG` or echoes its argument. Commands
that require storage still return `Not Implemented` from the current protocol
dispatcher because storage response payloads and CAS wire semantics are not yet
defined. The independent `memkv_storage` library provides the in-process
storage and expiration APIs without coupling them to networking.

## Build and test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

MemKV requires Linux because the networking target directly uses `epoll`,
`eventfd`, and `accept4`. The protocol library itself has no OS or socket
dependency.

## Run the raw networking process

```ini
# memkv.conf
log_level = info
listen_port = 6379
max_connections = 1024
```

```bash
./build/memkv_server --config memkv.conf
```

Send SIGINT or SIGTERM for graceful shutdown. Network output buffering is not
part of the completed raw networking milestone, so the executable does not yet
send serialized protocol responses. `ProtocolSession` provides the stable
parser/dispatcher/serializer boundary for that future transport adapter.

See [the build guide](docs/build.md), [Milestone 4 storage design](docs/storage_milestone4.md),
[Milestone 5 concurrency and expiration](docs/milestone5_concurrency_expiration.md),
[Milestone 6 WAL and crash recovery](docs/milestone6_wal_crash_recovery.md),
[protocol specification](docs/protocol.md), and [networking design](docs/networking_milestone2.md).
