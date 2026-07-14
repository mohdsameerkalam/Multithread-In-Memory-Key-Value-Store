# Milestone 1: Project Foundation

## Scope and completion

Milestone 1 establishes build, configuration, logging, error transport, build metadata, tests, and the benchmark result contract. It deliberately contains no key-value storage, command execution, protocol codec, TCP server, event loop, worker, or persistence implementation.

The server process validates its arguments and configuration, initializes logging, records startup and shutdown, and exits. This narrow lifecycle is the integration seam required by the roadmap without borrowing features from Milestone 5.

## Project structure

Public headers live under `include/memkv`. Implementations live under `src`, tests under `tests`, and benchmark artifacts under `benchmarks`. `memkv_foundation` is a concrete static library shared by the executable targets. The modules depend inward on small value types; no service locator or global singleton is used.

Alternatives considered were a header-only foundation library and one monolithic executable. A concrete library was chosen because it makes ownership and dependencies visible to CMake, avoids repeated compilation, and gives future modules a stable place to consume foundation APIs. More granular libraries would add ceremony before real module boundaries require them.

## Status and result transport

`Status` represents either allocation-free success or an owned error code/message. `Result<T>` is a discriminated union of `T` and an error `Status`. Its factories cannot construct a failed result with a successful status, so the success/error invariant is structural.

Exceptions were considered for configuration and command-line failures. Explicit results were selected because recoverable low-level failures remain visible in signatures and call sites. Exceptions are reserved for contract violations such as accessing the wrong `Result` alternative and for the top-level unexpected-failure boundary.

Construction, state checks, and access are O(1). Error construction is O(message length). `Result<T>` adds storage equal to the larger alternative plus variant metadata and supports move-only values. Instances have no shared state; separate instances are independently thread-safe.

Failure modes are explicit error codes with owned context. Calling `value()` on failure or `error()` on success violates the documented precondition and raises `std::bad_variant_access`.

The error-code enum can grow without changing transport ownership. A `Result<void>` specialization can be introduced when a real API needs it; Milestone 1 does not add that unused abstraction.

## Configuration

`Config::load` parses strict `key=value` text. The only Milestone 1 property is `log_level`, defaulting to `info`. Unknown keys and duplicates are rejected to catch deployment typos rather than silently changing behavior.

JSON, TOML, environment variables, and a third-party parser were considered. A strict line format was selected because the current schema has one field, requires no dependency, is easy to audit, and can be replaced behind the typed `Config` API if configuration complexity grows.

Parsing is O(file bytes), with O(longest line) temporary memory. Loading is synchronous during single-threaded startup. A `Config` is immutable through its public API after construction, so concurrent reads are safe when the owning code publishes it safely.

Failures include missing/unreadable files, read errors, malformed lines, empty keys or values, unknown keys, duplicate keys, and invalid log levels. Diagnostics include the module, path, and line number where applicable. No partial configuration escapes on failure.

Future configuration fields should remain typed and validated in this module. Networking or storage defaults must be added only in their scheduled milestones.

## Structured logging

`Logger` writes one JSON object per line with Unix epoch milliseconds, severity, module, message, and optional string fields. Both keys and values are JSON-escaped. The caller owns the output stream, and the logger stores a non-owning pointer with a documented lifetime requirement.

JSON lines were chosen over human-only text for stable parsing and future metrics correlation. A global logger was rejected because it hides ownership and complicates tests. An asynchronous queue was considered but deferred: it introduces lifecycle, capacity, loss-policy, and background-thread concerns that are not required in this milestone.

Each emitted record is O(record bytes) and is streamed without building an intermediate record string. Filtered records are O(1). A per-instance mutex serializes complete writes because standard streams do not guarantee that a multi-operation record remains atomic across threads. This is justified for low-volume lifecycle/error logging; per-request logging is prohibited by the architecture unless sampled. The concurrency test verifies that 800 records from eight threads remain complete.

The logger does not own or close the stream. Stream exceptions propagate to the caller; ordinary stream error bits remain observable on the caller-owned stream. Logging is not a durable sink and a process crash may lose buffered records. Future sinks can be composed above the same structured field model when a concrete requirement appears.

## Build metadata

CMake supplies project version, abbreviated Git revision, compiler identity, and build configuration as compile-time metadata. `unavailable` is emitted when the source tree has no resolvable `HEAD`.

A build timestamp was deliberately excluded because it would make otherwise identical builds non-reproducible. Runtime Git commands were also rejected because deployed binaries may not include repository metadata. All metadata accessors are O(1), immutable, and thread-safe.

## Benchmark foundation

The benchmark binary has complete `--list`, `--schema`, and `--help` behavior. Its Milestone 1 registry is empty because no performance feature exists yet; inventing a synthetic workload would not measure a roadmap feature. The checked-in JSON Schema is embedded into the executable at configure time so the file and CLI cannot drift.

The schema records workload name, Git revision, build type, environment, configuration, throughput, P50/P95/P99/P99.9 latency, memory bytes, and errors. Future milestone benchmarks must run in Release mode with warmup and environment metadata as defined in [Benchmarking](benchmarking.md).

No throughput or latency KPI is claimed for Milestone 1. Expected KPI fields are defined, but measured values begin with the milestone that implements the corresponding hot path.

## Verification

Unit coverage includes defaults, valid and invalid configuration, logger initialization/filtering/escaping, concurrent logging, status invariants, result errors, move-only values, and invalid variant access.

Integration coverage starts and exits the server, rejects invalid configuration before startup, validates build metadata output, lists registered benchmarks, and validates the benchmark schema surface.

