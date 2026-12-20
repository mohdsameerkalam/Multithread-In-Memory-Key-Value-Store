# Implemented Networking and Protocol Adapter

## Scope note

The repository roadmap originally numbers storage as Milestone 2 and schedules
basic TCP/epoll as Milestones 5 and 6. This implementation follows the requested
Milestone 2 networking scope without marking the roadmap's storage milestone
complete. The architecture in `architecture.md`, `thread_model.md`, and
`networking.md` remains unchanged.

The original raw-byte milestone has since been extended with incremental
protocol sessions, storage-backed dispatch, ordered response output, and bounded
backpressure. This document describes the current production path.

## Responsibilities and interaction

- `UniqueFd` is the sole move-only descriptor owner and closes exactly once.
- `EventLoop` owns an epoll instance. It translates typed interests into Linux
  flags and returns bounded batches without hot-loop heap allocation.
- `TcpListener` creates an IPv4 wildcard listener with `SO_REUSEADDR`, accepts
  with `SOCK_NONBLOCK | SOCK_CLOEXEC`, enables `TCP_NODELAY`, and reports peer
  addresses.
- `Connection` owns one accepted socket, a process-unique monotonic ID, its peer
  address, and a bounded output buffer. Reads and writes classify data,
  would-block, EOF, and errors explicitly.
- `ConnectionManager` is the single-reactor owner of live connections and
  enforces `max_connections`.
- `TcpServer` composes the modules. It owns the wake `eventfd`, fixed event/read
  buffers, acceptance/read/write budgets, lifecycle state, and handler dispatch.
- `ProtocolConnectionHandler` owns one incremental `ProtocolSession` per live
  connection and returns serialized response bytes without owning sockets.

## Event loop and socket lifecycle

`start()` validates bounds, creates epoll/eventfd/listener resources, registers
the listener and wake descriptor, and allocates the two reusable loop buffers.
`run()` blocks in `epoll_wait`, drains accepts and reads to `EAGAIN` within
per-event fairness budgets, and classifies hangups and failures. Level-triggered
registration guarantees budget-limited descriptors are offered again.

An accepted socket moves from `TcpListener::accept_one` into the manager, is
registered with epoll, and only then produces `on_connected`. EOF, hangup,
network failure, handler request, and server shutdown all converge on one
idempotent removal path: unregister, shutdown/close through RAII, update the
active count, and invoke `on_disconnected`.

`stop()` is the only cross-thread mutation. It atomically requests shutdown and
writes to `eventfd`, waking a blocked reactor. The reactor stops accepting and
closes all active clients before releasing listener, wake, and epoll descriptors.
The executable blocks SIGINT/SIGTERM and uses a dedicated signal-waiting thread
to call this safe stop path; this is lifecycle coordination, not a worker pool.

## Design properties

Descriptor registration, reads, accepts, and closes are O(1) amortized. Closing
all clients is O(n). Memory is O(n) for connection records plus fixed O(1)
reactor buffers. Accepted connections require one map node and peer-address
string; the read hot path performs no allocation.

One reactor scales to many mostly idle or moderately active connections without
a thread per client. Accept and read budgets prevent a single readiness event
from monopolizing the loop. The configured connection cap bounds manager memory.

All listener, epoll, connection-manager, connection, and handler operations are
owned by the thread executing `run()`. Handler callbacks are serialized on that
thread. `stop()`, `running()`, and active-count observation are thread-safe.
`start()` and `run()` must be lifecycle-coordinated by their owner; destroying a
server while `run()` executes is not supported.

## Output and backpressure

Responses are appended only when the resulting per-connection pending bytes fit
`maximum_pending_write_bytes`. The reactor attempts an immediate non-blocking
flush, subscribes to `EPOLLOUT` while bytes remain, and removes write interest
when drained. `MSG_NOSIGNAL` prevents a disconnected peer from terminating the
process. A protocol error may queue its final response and mark the connection
close-after-write, so the error is not discarded before shutdown.

## Limitations and extension points

There is no idle timeout, TLS, IPv6 listener, multi-reactor `SO_REUSEPORT`
configuration, or full network metrics subsystem. Commands currently execute
synchronously in the reactor callback. Worker integration requires a bounded
cross-thread queue, an `eventfd` completion wakeup, per-connection sequencing,
and generation checks for stale responses; connection output buffering is
already implemented.
