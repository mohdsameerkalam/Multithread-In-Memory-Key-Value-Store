# Coding Guidelines

## Purpose

This document defines implementation standards for the C++20 codebase. It is intended to keep the project maintainable, testable, measurable, and credible as a production-style systems project.

See also:

- [Architecture](architecture.md)
- [Roadmap](roadmap.md)
- [Thread Model](thread_model.md)
- [Benchmarking](benchmarking.md)

## Language and Platform

- Use Modern C++20.
- Target Linux only.
- Prefer standard library facilities unless a Linux system API is required.
- Do not add portability abstractions for non-Linux platforms.
- Keep dependencies minimal and justified.

## Design Style

Prefer:

- Explicit ownership.
- Small modules.
- Clear invariants.
- RAII for resources.
- Value types for simple data.
- Dependency injection for testability where useful.
- Concrete implementations until a real variation point exists.

Avoid:

- Premature frameworks.
- Deep inheritance hierarchies.
- Hidden global state.
- Unbounded queues.
- Unmeasured optimizations.
- Clever lock-free code without strong justification and tests.

## Error Handling

Use explicit status/result types for recoverable errors.

Use exceptions only if the project explicitly standardizes on them. For low-level systems paths, explicit errors are preferred because they make failure paths visible.

Error messages should include enough context to debug:

- Module.
- Operation.
- Relevant ID, path, opcode, or connection.
- System error where applicable.

## Resource Management

Use RAII wrappers for:

- File descriptors.
- Memory allocations.
- Locks.
- Threads.
- Temporary files.
- Sockets.

Every resource-owning type must define:

- Ownership semantics.
- Move behavior.
- Destruction behavior.

Copying resource owners should usually be disabled.

## Concurrency Rules

The ownership model from [Thread Model](thread_model.md) is mandatory.

Rules:

1. IO threads do not mutate storage.
2. Workers mutate only their owned shards.
3. Background services schedule storage work through workers.
4. Cross-thread queues must be bounded or memory-accounted.
5. Metrics on hot paths should be per-thread.
6. No blocking IO in worker hot paths except defined WAL coordination.
7. No nested storage locks for cross-shard commands.

Every shared data structure must document:

- Which thread owns it.
- Which threads may read it.
- Which threads may mutate it.
- Required synchronization.

## Memory Guidelines

Storage allocations should go through the memory engine once that milestone is implemented.

Rules:

- Avoid unnecessary copies on request path.
- Avoid storing `std::string` in hot object metadata if a byte-span/reference model is more appropriate.
- Keep hot metadata compact.
- Avoid false sharing in per-thread counters.
- Align frequently updated per-thread structures to cache-line boundaries where appropriate.
- Measure before optimizing layout aggressively.

## Networking Guidelines

Networking code must:

- Use non-blocking sockets in the epoll implementation.
- Enforce frame and buffer limits.
- Treat malformed client input as normal operational behavior.
- Preserve response order per connection.
- Avoid unbounded output buffering.
- Handle disconnects at any point in request processing.

See [Networking](networking.md).

## Persistence Guidelines

Persistence code must prioritize correctness.

Rules:

- WAL records are versioned.
- WAL records have checksums.
- Recovery is strict by default.
- Manifest updates are atomic.
- Snapshot files are written to temporary paths before rename.
- Truncated final WAL record is allowed.
- Corrupt middle WAL record is fatal unless explicit repair mode exists.

See [Persistence](persistence.md).

## Testing Standards

Every feature must include:

- Unit tests for local behavior.
- Integration tests for module interaction.
- Negative tests for invalid input.
- Stress or benchmark coverage if performance-sensitive.

Tests should be deterministic by default. Randomized tests must print or store seeds.

Test names should describe behavior, not implementation details.

## Benchmark Standards

Benchmarks must:

- Run in release mode.
- Include warmup.
- Emit JSON.
- Record environment metadata.
- Report P50/P95/P99 latency where relevant.
- Avoid claiming results without hardware/config details.

See [Benchmarking](benchmarking.md).

## Logging Standards

Logs should be structured and useful.

Include:

- Timestamp.
- Severity.
- Module.
- Message.
- Error code where applicable.
- Context fields.

Avoid logging on every hot-path request unless explicitly sampling or debugging.

## Metrics Standards

Metrics names should be stable and documented.

Preferred categories:

- `net.*`
- `protocol.*`
- `worker.*`
- `storage.*`
- `memory.*`
- `ttl.*`
- `eviction.*`
- `wal.*`
- `snapshot.*`
- `recovery.*`
- `observability.*`

Metrics updates on hot paths should use thread-local counters and periodic aggregation.

## Documentation Standards

When adding a major feature, update:

- Relevant module documentation.
- Roadmap status if appropriate.
- Benchmark documentation if new metrics or workloads are added.
- Command semantics if user-visible behavior changes.

Docs should describe:

- Behavior.
- Invariants.
- Failure modes.
- Metrics.
- Testing strategy.
- Known limitations.

## Code Review Checklist

Before merging a feature, verify:

- Does it compile in a clean build?
- Are unit tests included?
- Are integration tests included?
- Are resource limits respected?
- Are errors handled explicitly?
- Are ownership rules documented?
- Are metrics added where needed?
- Is benchmark coverage added for performance-sensitive changes?
- Does documentation reflect behavior?
- Does the change avoid unrelated refactoring?

## Performance Review Checklist

For hot-path code, ask:

- How many allocations happen per request?
- How many copies happen per request?
- Does this touch shared atomics?
- Does this move cache lines across threads?
- Does it add blocking work to IO or worker loops?
- Does it increase tail latency?
- Is the impact measurable?

