# Build and Test

## Supported platform

MemKV targets Linux and C++20. Networking directly requires Linux `epoll`,
`eventfd`, `accept4`, and non-blocking socket APIs. Required tools are CMake
3.20+, GCC 10+ or a suitable Clang release, a build tool, and POSIX threads.
There are no third-party runtime or test dependencies.

## Configure, build, and test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The same configurations are checked in as `debug`, `release`, `asan`, and
`tsan` CMake presets. For example:

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Release build:

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel
ctest --test-dir build-release --output-on-failure
```

All targets use C++20 without compiler extensions and enable `-Wall`, `-Wextra`,
`-Wpedantic`, `-Wconversion`, and `-Wshadow`.

## Targets

- `memkv_foundation`: configuration, logging, error transport, and build metadata.
- `memkv_storage`: concurrent bucket-group hash table and in-process command semantics.
- `memkv_persistence`: segmented WAL, snapshots, integrity validation, and recovery.
- `memkv_wal_benchmark`: WAL write, sync, recovery, and replay harness.
- `memkv_protocol`: command model, validation, parser, dispatcher, serializer,
  and per-client protocol session.
- `memkv_network`: listener, reactor, connections, bounded output, and lifecycle.
- `memkv_server_support`: per-connection protocol/storage adapter.
- `memkv_server`: configured, WAL-backed binary-protocol TCP database.
- `memkv_benchmark`: reproducible multi-mode benchmark controller and reports.
- `memkv_storage_benchmark`: measured GET, SET, mixed, and scaling harness.

CTest runs foundation, protocol, network, storage unit/concurrency, storage stress, server CLI, and benchmark CLI tests.
`unit.protocol` covers valid and invalid commands, malformed frames, empty and
truncated streams, configured large-frame limits, binary-safe arguments,
partial packets, and multiple pipelined commands in one packet.

The socket-independent protocol target can also be tested directly:

```bash
cmake --build build --target memkv_protocol_tests
./build/memkv_protocol_tests
```

## Server configuration

```ini
log_level = info
listen_port = 6379
max_connections = 1024
```

`listen_port` accepts `0..65535`; zero requests a kernel-selected test port.
`max_connections` accepts `1..1000000`. Unknown, duplicate, malformed, and
out-of-range settings prevent startup.

## Sanitizers

AddressSanitizer and UndefinedBehaviorSanitizer can run together:

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMEMKV_ENABLE_ASAN=ON -DMEMKV_ENABLE_UBSAN=ON
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure
```

ThreadSanitizer must use a separate build because it is incompatible with ASan:

```bash
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DMEMKV_ENABLE_TSAN=ON
cmake --build build-tsan --parallel
ctest --test-dir build-tsan -R 'unit.storage|stress.storage' --output-on-failure
```

Some WSL2 kernel/runtime combinations abort GCC ThreadSanitizer before `main`
with `unexpected memory mapping`. That is a sanitizer-runtime incompatibility,
not a passing or failing race report; run the same build on native Linux when it
occurs. ASan+UBSan is supported under WSL2 and should still be run there.

See [the Milestone 4 storage design](storage_milestone4.md) for API semantics,
locking, stress tests, and benchmark commands.

## WAL persistence

The normal configure/build/test commands build and run `unit.persistence`. To run
only persistence coverage and list its benchmarks:

```bash
ctest --test-dir build -R unit.persistence --output-on-failure
./build-release/memkv_wal_benchmark --list
```

See [Milestone 6 WAL and crash recovery](milestone6_wal_crash_recovery.md) for
the format, guarantees, failure behavior, and benchmark commands.
