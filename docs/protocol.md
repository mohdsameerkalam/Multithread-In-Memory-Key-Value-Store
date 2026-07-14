# Protocol Layer

## Scope and architecture

This milestone implements the socket-independent layer between networking and a
future storage-backed executor:

```text
raw byte chunk
    -> ProtocolParser
    -> CommandRequest
    -> ICommandDispatcher
    -> CommandResponse
    -> ResponseSerializer
    -> serialized response frame
```

`ProtocolSession` composes that lifecycle for one client stream. It accepts byte
spans and returns ordered response buffers plus a connection-close decision. It
does not include a socket, connection ID, logger, worker, or storage dependency.
Networking remains unaware of opcodes and commands.

The repository roadmap separates the command layer (Milestone 3) and binary
codec (Milestone 4). The requested Milestone 3 combines those two protocol
slices. This does not mark the roadmap's storage milestone complete and does not
implement storage behavior.

## Wire format

All integers use network byte order. Frames are constructed field-by-field;
native structure packing is never placed on the wire.

Request header, 18 bytes:

```text
offset  size  field
0       2     magic       = 0x4D4B ("MK")
2       1     version     = 1
3       1     opcode
4       2     flags       = 0 in version 1
6       8     request_id
14      4     body_length
```

Every request body uses a command-neutral binary-safe argument representation:

```text
argument_count                  uint16
repeat argument_count times:
    argument_length             uint32
    argument_bytes              byte[argument_length]
```

Response headers have the same size and offsets, with byte 3 containing status
instead of opcode. The response body is the binary payload or UTF-8 diagnostic.

Opcodes:

| Opcode | Command | Valid argument count |
|---:|---|---|
| `0x01` | PING | 0 or 1 |
| `0x10` | GET | 1 |
| `0x11` | SET | 2 |
| `0x12` | DELETE | 1 |
| `0x13` | EXISTS | 1 |
| `0x14` | TTL | 1 |
| `0x19` | EXPIRE | key and TTL milliseconds |
| `0x15` | MGET | 1 or more |
| `0x16` | MSET | one or more key/value pairs |
| `0x17` | INCR | key and optional delta |
| `0x18` | DECR | key and optional delta |

Keys are binary-safe and must be non-empty. Values and PING payloads may be
empty. Numeric interpretation is storage/command business logic and is not
performed in this milestone.

Response statuses:

| Value | Meaning |
|---:|---|
| 0 | success |
| 1 | malformed request |
| 2 | unsupported version |
| 3 | unknown command |
| 4 | invalid request shape |
| 5 | frame or input buffer too large |
| 6 | recognized but not implemented |
| 7 | internal error |

`PING` succeeds with `PONG`, or echoes its single argument. All recognized
storage-dependent commands currently return status 6 and `Not Implemented`.

## Parsing algorithm and pipelining

`ProtocolParser` owns an incremental byte buffer and a consumed offset. On each
feed it:

1. Compacts previously consumed bytes.
2. Enforces the configured buffered-input limit before appending.
3. Waits until an entire 18-byte header is available.
4. Validates magic, version, opcode, flags, and declared body size.
5. Waits without error when a declared frame is split across network packets.
6. Decodes bounded length-prefixed arguments and rejects truncation or trailing
   bytes.
7. Applies command arity and non-empty-key validation.
8. Advances to the next frame until no complete frame remains.

Therefore one input packet may yield zero, one, or many command objects. A
`ProtocolSession` dispatches and serializes them in input order, preserving
pipelined response order. An empty feed produces no command. `finish()` reports
a non-empty partial frame as truncated; a connection that sent no bytes is not a
protocol error.

Default limits are a 1 MiB request body, 2 MiB buffered input, and 1024 arguments
per frame. Limits are per parser/session and can be tightened by its owner.

## Error strategy

Malformed client input is represented by `ProtocolError`, not exceptions. When
the complete header is available, diagnostics retain its request ID. A session
serializes one typed error response and requests connection closure so corrupt
stream state cannot be reused. Commands decoded before a later malformed frame
in the same packet retain their ordered responses before the error response.

Allocation failures and impossible caller-side serializer payloads may still
raise standard exceptions; these are process/internal failures rather than
recoverable client protocol errors. No shared or global error state exists.

## Complexity and ownership

Header validation is O(1). Parsing a frame is O(frame bytes) because arguments
are copied into owned binary-safe command values. Serialization is O(response
bytes). A packet containing `n` bytes is O(n), excluding vector growth. Parser
memory is bounded by the configured input limit; decoded request ownership is
proportional to decoded argument bytes.

Parser/session objects are move-only and intended to be owned by one IO thread
for one client. Stateless validators, dispatchers, and serializers are safe for
concurrent calls when separately published; they mutate no shared state.

## Extension points and limitations

Future storage integration implements or replaces `ICommandDispatcher` while
keeping parsing, networking, and serialization unchanged. New opcodes require a
new `CommandType`, opcode mapping, and validation rule, but no networking change.
Alternative protocol adapters can produce the same `CommandRequest` abstraction.

This milestone deliberately has no storage engine, router, worker queue, command
side effects, response output queue, network backpressure, metrics, or protocol
benchmark. The existing raw TCP process does not yet write response buffers;
that requires the bounded non-blocking output path documented as future work in
the networking milestone.
