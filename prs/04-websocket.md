# PR 4: WebSocket

| | |
|---|---|
| Branch | `pr/04-websocket` |
| Base | `master` at `a782fe7d` |
| State | merged as [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) (`e71968ba`) |
| Changed in review | the `accept()` errors use `SEXXX` defines (added to `src/impl/socket.hpp`) and are handled the same way on every platform; the tests run on Windows too; the descriptor exhaustion test was dropped, as it depends on POSIX resource limits; the handshake limit test sends 16 KB + 1 byte instead of 64 KB. The rest of this file describes the version before the review |
| Requested | by the maintainer on 2026-12-10 ("WebSocket") |
| Risk | medium: rejects frames and handshakes that are accepted today, and changes how the server reacts to `accept()` errors |
| Size | +339 −6 in 7 files: library +75 −6, tests +264 |
| Owns | `src/impl/wstransport.cpp`, `src/impl/tcpserver.cpp`, `src/impl/wshandshake.cpp`, `src/impl/socket.hpp`, `test/websocket_robustness.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slots) |
| Fixes | mutation M1, mutation M2, unit 5, unit 16 |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting. Attach graph 1 and
> `live/websocket-master-vs-pr.mp4` by dragging them into the description.

**Title:** Harden WebSocket frame parsing, handshake and accept loop

**Body:**

Three problems a remote peer can trigger, two of them before any authentication:

1. **Invalid 64-bit frame length.** RFC 6455 requires the most significant bit of a 64-bit payload length to be 0,
   but `parseFrame()` accepts any value. With `0xFFFFFFFFFFFFFFF2`, `frame.payload + length - buffer` wraps to 0, so
   the parser waits forever while the connection keeps buffering; with `0x8000000000000000`, the rest of the
   connection is silently ignored. Such a frame now closes the connection. The 16- and 64-bit lengths are also read
   and written with `memcpy` instead of through misaligned pointers, which UBSan reports today.
2. **Unbounded handshake.** While connecting, every chunk is appended to the buffer and the whole buffer is parsed
   again from the start. A client that never finishes its HTTP headers makes the buffer grow and costs quadratic CPU
   on the shared poll thread until the 30 s connection timeout. Incomplete headers over 16 KiB (the default of
   Node.js) are now rejected, with `431 Request Header Fields Too Large` on the server side.
3. **`accept()` errors stop the server for good.** Any error other than `EAGAIN` throws out of `TcpServer::accept()`,
   and `WebSocketServer::runLoop()` ends. Running out of file descriptors (`EMFILE`) is enough, or a connection
   aborted before it was accepted. The server now waits 100 ms and retries when out of descriptors or memory, and
   skips connections that failed before `accept()`, as `accept(2)` recommends for Linux.

**Tests:** `test/websocket_robustness.cpp`, with raw TCP clients so malformed input can be sent (POSIX only):

| Test | `master` | This PR |
|---|---|---|
| WebSocket frame length validation | **fail**: connection still open | pass |
| WebSocket large message (70000 bytes both ways, 64-bit length) | pass | pass |
| WebSocket handshake size limit (8 KB headers open, 64 KB unfinished are rejected) | **fail**: connection still open | pass |
| WebSocketServer descriptor exhaustion | **fail**: server stopped accepting | pass |

End to end, a `WebSocketServer` through the C API, attacked by a Python client (5 runs each):

| | `master` | This PR |
|---|---|---|
| Frame with an invalid 64-bit length, then 8 MiB | connection stays open, 0 of 5 closed within 20 s | closed after 0.3 s, 5 of 5 |
| 8 MiB of HTTP headers that never end | connection stays open, 11 s of CPU in 21 s | `431` and closed after 0.5 s, 0.03 s of CPU |
| Out of file descriptors for 1 s, then 20 new clients | server dead: 0 of 20 accepted | 20 of 20 accepted, no busy loop |

Handshake latency and message throughput are unchanged.

AI disclosure: _to be filled in by the contributor_

## 2. Deep dive

### Frame length

```cpp
} else if (frame.length == 0x7F) {
	...
	frame.length = ntohll(length);
	cur += 8;
	// RFC 6455: the most significant bit of a 64-bit length must be 0
	if (frame.length >> 63)
		throw std::runtime_error("WebSocket frame length is invalid");
}
```

What `master` does with such a length depends on the value, because `parseFrame()` returns
`frame.payload + length - buffer`, the offset of the next frame:

- **`0xFFFFFFFFFFFFFFF2`** (and nearby values): the sum wraps around. With a 14-byte header the result is exactly 0,
  which means "need more data". The parser waits until `maxMessageSize` bytes have arrived, then returns 0 again on
  every chunk, unmasking `maxMessageSize` bytes each time, while the buffer keeps growing.
- **Slightly larger values** wrap to a small positive offset: the parser continues inside the payload and treats
  attacker-chosen bytes as frames.
- **`0x8000000000000000` and other huge values:** the offset is beyond any buffer, so `mIgnoreLength` is set to
  nearly 2^63 and everything the peer sends afterwards is dropped, while the connection stays open.

The exception is caught in `WsTransport::incoming()` like any other parsing error and ends the connection, so the
server's `WebSocket` gets its closed callback. A peer that announces a legal but huge length (below 2^63) is not
affected: that remains a valid frame, truncated to `maxMessageSize` as before.

**Misaligned access:** the lengths were read with `*reinterpret_cast<const uint64_t *>(cur)` at offset 2 of the
buffer, and written the same way in `sendFrame()`. That is undefined behaviour, reported by UBSan as "load of
misaligned address", and can fault on strict-alignment CPUs. `memcpy` compiles to the same instruction on x86.

### Handshake limit

```cpp
// The headers are still incomplete
if (state() == State::Connecting && mBuffer.size() > MAX_HANDSHAKE_SIZE) {
	if (mIsClient)
		throw WsHandshake::Error("WebSocket HTTP response is too large");
	else
		throw WsHandshake::RequestError("WebSocket HTTP request is too large", 431);
}
```

The check runs after the parse attempt, only when the headers are still incomplete. Checking before parsing
(mutant M4) would also reject a complete handshake that arrives together with a large first message in one chunk.
Plain TCP delivers at most 4 KiB per read, so that cannot happen there, but TLS or a proxy may deliver larger chunks.

The limit also bounds the quadratic re-parsing: at most 16 KiB are scanned per chunk.

`RequestError` already makes the server answer with an HTTP error before failing the connection. `431` is added to
`GetHttpErrorName()`, so the status line reads `431 Request Header Fields Too Large`.

### Accept loop

```cpp
} else if (int err = sockerrno; isResourceError(err)) {
	// Out of descriptors or memory: retry once some have been released
	PLOG_WARNING << "TCP server failed to accept a connection, errno=" << err;
	lock.unlock();
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
} else if (!isTransientError(err)) {
	PLOG_ERROR << "TCP server failed, errno=" << err;
	throw std::runtime_error("TCP server failed");
}
```

- **Resource errors** (`EMFILE`, `ENFILE`, `ENOBUFS`, `ENOMEM`; `WSAEMFILE`, `WSAENOBUFS` on Windows): the pending
  connection stays in the listen queue, so `poll()` returns at once. Without the wait, the accept thread spins at
  100% CPU until a descriptor is free (mutant M6). The wait happens without the socket mutex, so `close()` is not
  delayed by more than one wait.
- **Transient errors** of the pending connection (`ECONNABORTED`, `EPROTO`, the network errors listed in `accept(2)`,
  and `ECONNRESET`): skip it and accept the next one.
- **Anything else** still stops the server, as before.

### ABI

No change: three `.cpp` files.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/websocket_robustness.cpp`](../test/websocket_robustness.cpp) | the four tests of this PR |
| `test/main.cpp` | 4 registrations after `WebSocketServer TLS concurrent send and receive`, not on Windows |
| `CMakeLists.txt` | `test/websocket_robustness.cpp` added to `TESTS_SOURCES` |

### Unit tests

- **Frame length:** a raw client completes the handshake, sends a masked binary frame header with the length
  `0xFFFFFFFFFFFFFFF2`, then 512 KiB of payload; the server must close the connection within 3 s. The same with
  `0x8000000000000000`.
- **Large message:** a `WebSocket` client sends 70000 bytes, the server echoes them, both sides compare byte for
  byte. This is the 64-bit length path with valid data, a neighbour of the fix.
- **Handshake limit:** a handshake with an 8000-byte `Cookie` header must still get `101`, so the limit is not too
  low. Then a client sends 64 KiB of headers without the empty line; it must get `431` and a closed connection
  within 3 s.
- **Descriptor exhaustion:** the test lowers `RLIMIT_NOFILE` to the lowest free descriptor, connects a raw client so
  the server's `accept()` fails with `EMFILE`, waits 300 ms and restores the limit. A new `WebSocket` client must
  then open within 5 s.

### Mutation testing

| Mutant | Unit tests | End to end |
|---|---|---|
| `master` | frame length, handshake limit and descriptor exhaustion fail | the three attack scenarios fail |
| M1: no check of the top bit | frame length fails | invalid frame length: stays open, 5 of 5 |
| M2: lengths read through a misaligned pointer | pass on x86; under UBSan: "load of misaligned address" | UBSan reports it in 5 of 5 runs of frame length and large message |
| M3: no handshake limit | handshake limit fails | endless headers: stays open, 11 s of CPU |
| M4: limit checked before parsing | pass | pass |
| M5: resource errors stop the server | descriptor exhaustion fails | 0 of 20 new clients accepted |
| M6: no wait on resource errors | pass | 100% CPU while out of descriptors |
| M7: transient errors stop the server | pass | pass |
| this PR | pass | pass |

- **M4 is equivalent with plain TCP:** `TcpTransport` delivers at most 4 KiB per read, so a complete handshake is
  always parsed before the buffer can exceed 16 KiB. The check stays after parsing so it does not depend on how
  TLS or a proxy splits the stream.
- **M6** only costs CPU, which the unit test does not measure; the end-to-end run does.
- **M7 is not covered:** on Linux, `accept()` reports `ECONNABORTED` or `EPROTO` only in narrow races that a test
  cannot trigger reliably over loopback. The list follows `accept(2)`.

### End to end

Harness in [`04-websocket/e2e/`](04-websocket/e2e/):

- **API:** a `WebSocketServer` and `WebSocket` clients through the C API from Python ctypes; the attacks come from
  raw Python sockets in the same process.
- **Processes:** every run in its own process.
- **Builds:** `master`, this PR, the mutants M1 and M3–M7, and ASan/UBSan builds of this PR and of M2, loaded with
  `LD_PRELOAD` of the sanitizer runtimes.
- **Scenarios:**

| Scenario | What happens |
|---|---|
| `frame_length` | after the handshake, a frame with the length `0xFFFFFFFFFFFFFFF2`, then 8 MiB of payload; gives up after 20 s |
| `handshake_flood` | `GET` and then 8 MiB of header lines without the empty line; gives up after 20 s |
| `fd_exhaustion` | the descriptor limit lowered for 1 s with a connection pending, then 20 new clients |
| `large_message` | 70000 and 200000 bytes through an echo server, compared byte for byte |
| `handshakes` | regression: 300 complete handshakes one after the other |
| `messages` | regression: 20000 messages of 1 KiB from a C API client, echoed by the server |

5 runs per build and scenario. The regression scenarios ran again 10 times with `master` and this PR alternating.

![Runs that behave correctly per build and mutant](04-websocket/1-outcome-matrix.png)

![Attacks](04-websocket/2-attacks.png)

![Out of file descriptors](04-websocket/3-descriptors.png)

![Regression: handshakes](04-websocket/4-handshakes.png)

![Regression: message throughput](04-websocket/5-messages.png)

![Live timeline](04-websocket/6-live-timeline.png)

![Live side by side: master left, this PR right](04-websocket/7-live.png)

In short:

| | `master` | This PR |
|---|---|---|
| Invalid frame length | stays open (gave up after 20 s), 5 of 5 | closed after 0.3 s, 5 of 5 |
| Endless headers | stays open, 11.2 s of CPU during the 21 s (median) | `431`, closed after 0.5 s, 0.03 s of CPU |
| A normal client during the header flood (live run) | pings answered in bursts, then not at all for about 3 s; CPU at 100% | unaffected |
| Out of descriptors, new clients afterwards | 0 of 20 | 20 of 20, 0% CPU meanwhile |
| 70 KB and 200 KB messages | intact | intact |
| UBSan | misaligned 64-bit load and store in `wstransport.cpp` (unit tests under UBSan) | clean (unit tests and end to end) |
| Handshake, connect to `101`, p50 / p95 (median of 10) | 0.102 / 0.179 ms | 0.100 / 0.150 ms |
| WebSocket messages of 1 KiB, echoed (median of 10) | 426 Mbit/s | 428 Mbit/s |

The throughput runs vary between rounds (378–474 Mbit/s on both builds); paired by round, this PR was faster in 5 of
10, so there is no difference.

Live recording, `master` left and this PR right: a client pings through the server every 100 ms while the three
attacks run one after the other: [`live/websocket-master-vs-pr.mp4`](04-websocket/live/websocket-master-vs-pr.mp4).

Raw data: [`stats.json`](04-websocket/stats.json), [`regression.json`](04-websocket/regression.json),
[`live/ticks.json`](04-websocket/live/ticks.json).

### Run

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/tests
```

End to end, with a release build of each version as `libdatachannel.so` (and optionally an ASan/UBSan build,
prefixed `asan:`):

```
python3 e2e/run.py <report_dir> 5 master=<master.so> pr=<pr.so> asan:pr=<asan-pr.so>
python3 e2e/regress.py <report_dir> 10 <master.so> <pr.so>
python3 e2e/ui.py <report_dir>/live/clip.mp4 master=<master.so> pr=<pr.so>
python3 e2e/report.py <report_dir>
```
