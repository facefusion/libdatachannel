# PR 4: WebSocket (proposal)

| | |
|---|---|
| Branch | `pr/04-websocket` (not created yet) |
| Base | `master` at `976f5757` |
| State | proposal |
| Requested | by the maintainer on 2026-12-10 ("WebSocket") |
| Fixes | mutation M1, mutation M2, unit 5 |
| Risk | medium: rejects frames and handshakes that are accepted today |
| Owns | `src/impl/wstransport.cpp`, `src/impl/tcpserver.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slot) |

All three are reachable by a remote peer, and two of them before any authentication.

## Problems

### Mutation M1: the 64-bit frame length is never validated

- **Where:** `WsTransport::parseFrame()`, `src/impl/wstransport.cpp:245-301`.
- **The bug:** RFC 6455 requires the most significant bit of a 64-bit length to be 0. Any value is accepted, and
  `frame.payload + length - buffer` overflows.
- **Trigger:** after the handshake, one frame header with length byte 0x7F and a length like `0xFFFFFFFFFFFFFFF2`.
- **Impact, depending on the value:**
  - `parseFrame()` returns 0 forever, so the buffer grows with every chunk past `maxMessageSize`, and each re-parse
    unmasks up to `maxMessageSize` bytes again;
  - or it returns a small number: the parser loses frame sync, and payload bytes are parsed as frames (frame
    injection).
- **Evidence:** found during mutation testing, confirmed by reading the code on `master`.

### Mutation M2: any `accept()` error other than EAGAIN stops the server

- **Where:** `TcpServer::accept()`, `src/impl/tcpserver.cpp:75`.
- **The bug:** every other error throws "TCP server failed". `WebSocketServer::runLoop()` only catches it at the
  outer level, logs FATAL, and the accept thread ends. The application is not told.
- **Trigger:** clients open connections until the process hits its file descriptor limit (EMFILE), or a client resets
  during the handshake (ECONNABORTED).
- **Impact:** remote denial of service: the server never accepts again.

### Unit 5: the handshake buffer has no size limit and is re-parsed on every chunk

- **Where:** `WsTransport::incoming()`, `src/impl/wstransport.cpp:122-138`.
- **The bug:** while connecting, every chunk is appended to `mBuffer` and the whole buffer is parsed again from the
  start.
- **Trigger:** a client that never finishes its HTTP headers.
- **Impact:** unbounded memory and quadratic CPU, before any authentication.
- **Evidence:** reproducer `WsHandshake.parseHttpRequest_hugeHeaders` on `qa/revamp-test-suite` (asserts the current
  behaviour; parser level only, medium confidence).

## Proposed fix

1. **M1:** read the 16- and 64-bit lengths with `std::memcpy` instead of through a cast pointer, and reject a 64-bit
   length with the top bit set as a protocol error: close with status 1002. A frame longer than `maxMessageSize`
   keeps its current handling. Reading through `memcpy` also fixes the misaligned read reported as unit 16, which is
   on the same lines.
2. **M2:** in the accept loop, retry on ECONNABORTED, EINTR and EPROTO; on EMFILE, ENFILE, ENOBUFS and ENOMEM log a
   warning, wait briefly (for example 100 ms) and retry; only other errors stop the server. Windows equivalents are
   handled through the existing `sockerrno` macros.
3. **Unit 5:** cap the handshake buffer (for example 16 KiB, like common HTTP servers) and fail the connection with
   HTTP 431 / a close when it is exceeded; search for the end of the headers only from the newly received bytes on.

## Tests

With the upstream test runner, in a new `test/websocket_robustness.cpp`, using a local `WebSocketServer` and a raw
TCP client so malformed bytes can be sent:

- **M1:** a frame with a 64-bit length with the top bit set closes the connection with 1002; a following valid frame
  on a new connection still works. Without the fix: the connection stays open and memory grows.
- **M2:** a server under file descriptor exhaustion (a lowered `RLIMIT_NOFILE` in a child process) recovers and
  accepts again once descriptors are free. Without the fix: it never accepts again.
- **Unit 5:** a client sending endless header lines is disconnected once the limit is hit; memory stays bounded.
- **Neighbours:** the same malformed frames from the server side against a `WebSocket` client, since `parseFrame()` is
  shared; a 70 KB message in both directions (exercises the 64-bit length path with valid data).
