# Networking

## Purpose

This document specifies the Linux networking layer, binary protocol, connection lifecycle, pipelining, backpressure, and network-facing failure behavior.

See also:

- [Architecture](architecture.md)
- [Thread Model](thread_model.md)
- [Benchmarking](benchmarking.md)
- [Coding Guidelines](coding_guidelines.md)

## Scope

Current implementation note: one reactor owns sockets, incremental protocol
sessions, and bounded response buffers. It executes commands synchronously
through the thread-safe sharded store. Sections describing IO-to-worker routing,
multiple IO threads, global network-buffer limits, and detailed metrics are the
documented scaling target, not claims about the current binary.

The networking layer owns:

- TCP listener sockets.
- Non-blocking client sockets.
- `epoll` event loops.
- Connection input buffers.
- Connection output buffers.
- Protocol frame boundaries.
- Request routing.
- Response ordering.
- Backpressure and connection limits.

The networking layer must not own storage semantics.

## Linux-Only Assumptions

The server targets Linux only. The implementation may use:

- `epoll`
- `eventfd`
- `timerfd`
- `sendmsg` / `writev`
- `accept4`
- `SO_REUSEADDR`
- `SO_REUSEPORT` where appropriate
- `TCP_NODELAY`

No portability layer is required for Windows or macOS.

## Event Loop Model

Each IO thread owns one `epoll` instance.

Responsibilities:

1. Accept new connections.
2. Read available bytes.
3. Decode complete frames.
4. Assign connection-local sequence numbers.
5. Route requests to workers.
6. Receive responses from workers.
7. Flush output buffers.
8. Close unhealthy or over-limit connections.

```mermaid
flowchart TD
    A[epoll_wait] --> B{Event Type}
    B -->|Accept| C[accept4 non-blocking client]
    B -->|Readable| D[Read into input buffer]
    B -->|Writable| E[Flush output buffer]
    B -->|Error/Hangup| F[Close connection]
    D --> G[Decode frames]
    G --> H[Route requests to workers]
    H --> A
    E --> A
    F --> A
```

## Connection State

Each connection owns:

- File descriptor.
- Connection ID.
- Generation number.
- Remote address.
- Input buffer.
- Output buffer.
- Decode state.
- Next request sequence.
- Next response sequence to emit.
- Pending out-of-order responses.
- In-flight request count.
- Backpressure state.
- Last activity timestamp.

Connection IDs may be reused only with generation checks.

## Binary Protocol

The first version uses a custom binary protocol.

Reasons:

- Efficient parsing.
- Explicit framing.
- Request IDs.
- Versioning.
- Typed errors.
- Better benchmarking control.

RESP compatibility may be added later as a protocol adapter.

## Frame Layout

All multi-byte integer fields must use a documented byte order. Network byte order is recommended for wire compatibility.

Request header:

```text
magic         uint16
version       uint8
opcode        uint8
flags         uint16
request_id    uint64
body_length   uint32
```

Body format is opcode-specific.

Response header:

```text
magic         uint16
version       uint8
status        uint8
flags         uint16
request_id    uint64
body_length   uint32
```

The protocol must reject:

- Invalid magic.
- Unsupported version.
- Unknown opcode.
- Body larger than configured max frame size.
- Truncated frame.
- Invalid command-specific body.

## Request IDs and Ordering

The protocol includes request IDs, but the first production version emits responses in request order per connection.

Request IDs are used for:

- Debugging.
- Metrics correlation.
- Future out-of-order multiplexing.

The IO thread assigns an internal connection sequence to every decoded request. Worker responses include this sequence. The IO thread buffers responses that complete early until all earlier responses have been emitted.

## Pipelining

Pipelining requirements:

- Decode multiple frames from one input buffer.
- Route each request independently.
- Preserve response order per connection.
- Enforce maximum in-flight requests per connection.
- Apply backpressure if output accumulates.

Pipelining benchmark dimensions are defined in [Benchmarking](benchmarking.md).

## Backpressure

Backpressure is mandatory. The server must not allow slow clients to grow memory without bound.

Required limits:

- `max_connections`
- `max_frame_size`
- `max_input_buffer_per_connection`
- `max_output_buffer_per_connection`
- `max_inflight_requests_per_connection`
- `global_network_buffer_limit`

Policy:

1. If input buffer exceeds limit, close connection with protocol error if possible.
2. If output buffer exceeds soft limit, stop reading from that connection.
3. If output buffer exceeds hard limit, close connection.
4. If in-flight request limit is reached, stop reading until responses drain.
5. If global network buffer limit is reached, stop accepting or shed connections according to configuration.

## Error Handling

Network errors should be classified:

- Client protocol error.
- Client disconnect.
- Timeout.
- Slow consumer.
- Server overload.
- Internal error.

Internal errors should be logged with connection ID and generation.

Protocol errors should not crash the server.

## Socket Options

Recommended defaults:

- Non-blocking sockets.
- Close-on-exec.
- `TCP_NODELAY` for latency-focused workloads.
- `SO_REUSEADDR` for development and restart convenience.
- `SO_REUSEPORT` only when multiple accept loops are used intentionally.

Socket buffer sizes should be configurable but not over-tuned before benchmarks.

## Public Interfaces

Conceptual interfaces:

```text
EventLoop
  run()
  stop()
  register_fd(fd, events)
  modify_fd(fd, events)
  unregister_fd(fd)

TcpServer
  start()
  stop()

Connection
  id()
  generation()
  read_available()
  queue_response(response)
  flush_output()
  close(reason)

ProtocolDecoder
  decode(input_buffer) -> decoded frames

ProtocolEncoder
  encode(response) -> bytes
```

These names are specification-level; implementation may choose exact C++ names, but responsibilities should remain intact.

## Testing Requirements

Unit tests:

- Input buffer append/consume.
- Output buffer append/consume.
- Partial frame decode.
- Multiple frame decode.
- Oversized frame rejection.
- Response ordering.
- Backpressure threshold state changes.

Integration tests:

- Single client set/get.
- Many clients.
- Pipelined requests.
- Malformed frames.
- Abrupt disconnect.
- Slow reader.
- Oversized payload.
- Server shutdown with active connections.

## Metrics

Required metrics:

- Active connections.
- Accepted connections.
- Closed connections by reason.
- Bytes read.
- Bytes written.
- Frames decoded.
- Protocol errors.
- Read syscalls.
- Write syscalls.
- `epoll_wait` calls.
- Events processed.
- Input buffer bytes.
- Output buffer bytes.
- In-flight requests.
- Backpressure activations.
- Per-request network latency.

## Benchmarks

Required network benchmarks:

- Single-client latency.
- Multi-client throughput.
- Pipelined throughput.
- Connection churn.
- Slow client memory pressure.
- Large payload throughput.

Each benchmark must report:

- Clients.
- Pipeline depth.
- Value size.
- Duration.
- Warmup.
- Throughput.
- P50/P95/P99/P99.9 latency.
- Error count.
- Memory usage.

See [Benchmarking](benchmarking.md).
