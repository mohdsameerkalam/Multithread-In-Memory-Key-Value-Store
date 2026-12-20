# Interview and Resume Guide

## What this project demonstrates

MemKV is strongest as evidence of systems reasoning, not as a claim to replace
Redis. The useful interview story is how correctness constraints cross module
boundaries:

- A mutation is acknowledged only after its WAL policy is satisfied.
- Eviction victims and the incoming value share one durable record, preventing
  crash-time resurrection.
- Snapshot capture and the WAL sequence form one point-in-time recovery boundary.
- TTL cleanup, eviction, and user deletes share mutation coordination so memory
  accounting decrements exactly once.
- Policy structures contain copied identifiers and never become storage truth.
- Per-connection input and output are bounded, and partial TCP writes remain in
  reactor-owned state until `EPOLLOUT`.

## Suggested resume bullets

Adapt these to measurements from your own Release benchmark runs:

- Built a Linux C++20 in-memory key-value database with a custom hash table,
  sharded concurrency, binary TCP protocol, TTL scheduling, and bounded
  non-blocking `epoll` networking.
- Designed crash-consistent persistence using checksummed segmented WAL records,
  atomic snapshots, deterministic replay, and compound durable LRU/LFU eviction
  transactions.
- Developed deterministic fault, recovery, concurrency, stress, and sanitizer
  tests plus a reproducible multi-client benchmark harness reporting throughput,
  tail latency, CPU/RSS, contention, and cache hit ratio.

Do not add throughput or latency numbers until they come from a saved Release
report on identified hardware.

## High-value design discussions

### Why a custom hash table?

It makes probe behavior, load factor, tombstones, resizing, and locality visible.
The trade-off is implementation risk compared with `std::unordered_map`, so the
randomized reference-model and stress tests are essential.

### Why shared-mutex shards?

Independent keys can proceed concurrently and reads share a shard lock. The
trade-off is cross-shard coordination; atomic MSET is deliberately limited to a
single shard, while MGET documents that it is not a global snapshot.

### Why not recompute eviction during recovery?

Access history is not durable, and recomputation can select different victims.
Persisting victim erases with the incoming put makes recovered state a function
of the log, not timing or policy implementation details.

### What would you build next?

Move command execution off the reactor through bounded worker queues, tag work
with connection generations, wake the reactor through `eventfd`, and reorder
completed responses per connection. Then implement safe WAL segment reclamation
at snapshot checkpoints and measure both changes with the existing harness.

## Demo checklist

1. Run the complete Debug test suite.
2. Run ASan+UBSan and TSan separately.
3. Start the server with a fresh data directory.
4. Pipeline SET/GET and show ordered responses.
5. Restart and demonstrate WAL recovery.
6. Run identical LRU and LFU workloads with one fixed seed.
7. Save the JSON and Markdown reports with compiler and hardware metadata.
