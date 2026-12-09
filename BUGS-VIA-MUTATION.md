# Bugs found via mutation testing

Mutation testing changes one line of library source at a time (for example `<` to `<=`, `&&` to `||`, a
constant off by one, a deleted statement), rebuilds, and runs the unit tests mapped to that file. A mutant the tests
catch is **killed**; one they don't catch **survives**. Every survivor was read and sorted into one of three groups:

- **Equivalent**: the change cannot be observed, or the line is not compiled in this build.
- **Missing test**: behaviour changes but no test checks it.
- **Bug**: the survivor exposed a defect in the original code. Each one below was confirmed by reading the code.

Tool: `test/unit/tools/mutate.py` (operators, incremental rebuild, per-file baseline check, resumable JSON output).

## Run

| Setting | Value |
|---|---|
| Commit | `4ba37197` on `qa/revamp-test-suite` |
| Build | Linux, Debug, OpenSSL 3.5 + libjuice (GnuTLS, Mbed TLS and libnice code is **not compiled**) |
| Sampling | At most 30 mutants per file, seed 1, 70 source files (`src/*.cpp`, `src/impl/*.cpp`) |
| Limits | 60 s per test run, 6 GiB data segment per test process, all workers in a 16 GiB systemd scope |
| Skipped | `src/impl/tlstransport.cpp`: its tests fail without any mutation (TLS test cleanup issue) |

The first attempt had no memory cap: a mutant that removed a bound made one test process grow to 34.6 GB and the
kernel OOM killer took down the desktop session. The caps above make a runaway mutant fail as an allocation error.

## Result

| | Count |
|---|---|
| Mutants generated | 1,693 |
| Did not compile | 64 |
| Killed | 1,191 (90 by timeout, 107 by crash) |
| Survived | 438 |
| **Raw score** | **73.1 %** (killed / compiled) |
| Survivors that are equivalent | 239, of which 115 are in code this build does not compile |
| Survivors that need a test | 193 |
| Survivors that exposed a bug | 6, plus 5 more bugs found while reading the code around survivors |
| **Adjusted score** | **85.7 %** (killed / (killed + missing test + bug)) |

Scores per area: parsers, packetizers, channels and the public C++ API reach 85–100 %. The weak spots are the
transports (ICE 10 %, DTLS 11 %, verified TLS 15 %, SCTP 40 %) and the C API (43 %). For the transports most
survivors are in GnuTLS, Mbed TLS or libnice branches: **untested** in this build, not proven correct. Covering them
needs the unit tests built against those backends in CI.

## Bugs

Numbered M1… to keep them apart from `BUGS-VIA-UNIT-TESTS.md` and `BUGS-VIA-INTEGRATION.md`.

### High

| # | Where | Bug | Trigger | Impact |
|---|---|---|---|---|
| M1 | `src/impl/wstransport.cpp:245-301` (`parseFrame`) | The 64-bit WebSocket frame length is never validated. RFC 6455 requires the top bit to be 0; any value is accepted, and `frame.payload + length - buffer` overflows. | After the handshake, one frame header with length byte 0x7F and a length like `0xFFFFFFFFFFFFFFF2`, then data. | Depending on the value: `parseFrame` returns 0 forever, so `mBuffer` grows with every chunk past `maxMessageSize` (memory exhaustion: no amplification, but no limit either; each re-parse also XORs up to `maxMessageSize` bytes again); or it returns a small number, the parser loses frame sync and payload bytes are parsed as frames (frame injection). Clients and servers. |
| M2 | `src/impl/tcpserver.cpp:75` | Any `accept()` error other than EAGAIN throws "TCP server failed". `WebSocketServer::runLoop` (`websocketserver.cpp:93`) catches it only at the outer level, logs FATAL and the accept thread ends. | Clients open connections until the process hits `RLIMIT_NOFILE` (EMFILE), or a client resets during accept (ECONNABORTED). | Remote denial of service: the server never accepts again, and the application is not told. Fix: retry on ECONNABORTED/EINTR/EPROTO, back off on EMFILE/ENFILE. |

### Medium

| # | Where | Bug | Trigger | Impact |
|---|---|---|---|---|
| M3 | `src/peerconnection.cpp:120-129, 220-245` | A pranswer is treated as the final answer: `HaveLocalOffer` + remote pranswer goes straight to `Stable`. `HaveRemotePranswer` and `HaveLocalPranswer` are never entered, so their `case` branches are dead. | `setLocalDescription(Offer)`, remote `pranswer`, then the real `answer`. | The final answer throws "Unexpected remote answer description in signaling state stable". Gateways that send early media (SIP interop) can never apply the final answer. |
| M4 | `src/impl/init.cpp:156-161` | When `doInit` fails after `PollService::start()` (for example a transport `Init` throws), the catch block joins the thread pool but not the PollService. | A failing global init, then another init. | `PollService::start()` assigns to a still-joinable `std::thread`: `std::terminate`. It also replaces `mSocks` under the running poll thread. Rare trigger. |

### Low

| # | Where | Bug | Impact |
|---|---|---|---|
| M5 | `src/impl/certificate.cpp:538, 549` (OpenSSL) | `BN_rand(serial, serialSize = 16, 0, 0)` takes **bits**, not bytes, and `top = 0` forces the top bit on: generated certificates get a serial in 32768–65535 (2^15 values) instead of 16 random bytes. The GnuTLS branch does use 16 bytes. | Serial collisions between certificates with the same issuer name ("libdatachannel"). DTLS checks fingerprints, so no direct security effect. |
| M6 | `src/rtppacketizer.cpp:61-67` | The two-byte header switch covers every extension ID except `colorSpaceId`. | With `colorSpaceId` ≥ 15 and nothing else forcing two-byte headers, `writeOneByteHeader` rejects the ID and the color-space extension is silently left out. |
| M7 | `src/av1rtpdepacketizer.cpp:47, 143` | LEB128 sizes are read with at most 4 bytes; AV1 allows up to 8, including padded forms like `85 80 80 80 00`. | A 5–8 byte `obu_size` corrupts the OBU (stray size bytes in the payload, wrong length); a long element length drops the rest of the packet. Legal but uncommon in encoders. |
| M8 | `src/impl/utils.cpp:88` | `base64_encode` reserves `3 * ((n + 3) / 4)` (≈ 0.75 n) instead of `4 * ((n + 2) / 3)` (≈ 1.33 n). | Always reallocates while encoding. Performance only. |

### Found by reading, in code this build does not compile

| # | Where | Bug |
|---|---|---|
| M9 | `src/impl/certificate.cpp:118-129` (GnuTLS) | `gnutls_certificate_get_x509_crt` returns the whole chain: `assert(crt_list_size == 1)` aborts Debug builds for a PEM chain, and `free_crt_list` frees only `crt_list[0]`, leaking the rest. |

### Unconfirmed

| # | Where | Suspicion |
|---|---|---|
| M10 | `src/impl/transport.cpp:39-56` | `onRecv()` replays buffered messages after releasing `mPendingMutex`, while a concurrent `recv()` can already deliver a newer message: delivery order may flip during a handshake (TLS over TCP). Needs a targeted race test. |

Three bugs the triage turned up already had disabled reproducers but were missing from `BUGS-VIA-UNIT-TESTS.md`;
they are now rows 60–62 there (SCTP partial PPIDs, TLS `close_notify` never sent, DSCP lost in SRTP).

## Most valuable missing tests

Each of these would kill several survivors and pins down behaviour that matters:

1. **Thread pool** (`impl/threadpool.cpp:37, 88, 90`): `join()` with a busy worker returns; all queued tasks run before `join()`; an immediate task is not blocked by a delayed one.
2. **WebSocket server timeout** (`impl/websocketserver.cpp:81`): a silent raw TCP client is dropped after `connectionTimeout`, not after 30 s (slowloris).
3. **Empty binary message in the C API** (`capi.cpp:935`): `rtcReceiveMessage` must consume it; the mutant loops on it forever.
4. **12-byte data channel OPEN** (`impl/datachannel.cpp:338`): empty label and protocol, as browsers send for `createDataChannel("")`.
5. **sha-384 / sha-512 fingerprints** (`impl/peerconnection.cpp:233`): a remote SDP with those fingerprints must connect.
6. **H264 with RTP header extensions** (`h264rtpdepacketizer.cpp:62`) and **H265 FU/AP with padding** (`h265rtpdepacketizer.cpp:69-122`).
7. **Truncated VP8/VP9 descriptors under ASan** (`vp8rtpdepacketizer.cpp:110-135`, `vp9rtpdepacketizer.cpp:127-210`): unpadded packets that end exactly at each optional field; covers about 15 survivors.
8. **DTLS retransmission timing** (`impl/dtlstransport.cpp:1047`): 1 s, 2 s, 4 s … and Failed after about 31 s against a silent peer.
9. **IPv4 client on a dual-stack server** (`impl/tcptransport.cpp:32-45`): remote address is `127.0.0.1`, not `::ffff:127.0.0.1`; kills 5 mutants.
10. **C API configuration fields** (`capi.cpp` 430, 439, 1876, 1886, 1942, 1947, 1968): each `rtcConfiguration`, `rtcWsServerConfiguration` and `rtcSctpSettings` field is actually applied.

## Score per file

| File | Killed | Survived | Score |
|---|---|---|---|
| `src/impl/icetransport.cpp` | 3 | 27 | 10% |
| `src/impl/dtlstransport.cpp` | 3 | 25 | 11% |
| `src/impl/verifiedtlstransport.cpp` | 3 | 17 | 15% |
| `src/impl/sha.cpp` | 3 | 9 | 25% |
| `src/rtppacketizationconfig.cpp` | 2 | 4 | 33% |
| `src/impl/certificate.cpp` | 10 | 19 | 34% |
| `src/impl/tls.cpp` | 10 | 19 | 34% |
| `src/impl/dtlssrtptransport.cpp` | 9 | 16 | 36% |
| `src/impl/pollinterrupter.cpp` | 11 | 19 | 37% |
| `src/impl/sctptransport.cpp` | 12 | 18 | 40% |
| `src/capi.cpp` | 13 | 17 | 43% |
| `src/impl/tcptransport.cpp` | 14 | 16 | 47% |
| `src/impl/init.cpp` | 15 | 15 | 50% |
| `src/impl/tcpserver.cpp` | 15 | 14 | 52% |
| `src/vp9rtpdepacketizer.cpp` | 17 | 13 | 57% |
| `src/vp8rtpdepacketizer.cpp` | 17 | 13 | 57% |
| `src/global.cpp` | 9 | 6 | 60% |
| `src/impl/websocket.cpp` | 19 | 11 | 63% |
| `src/av1rtpdepacketizer.cpp` | 19 | 10 | 66% |
| `src/candidate.cpp` | 16 | 8 | 67% |
| `src/h264rtpdepacketizer.cpp` | 20 | 9 | 69% |
| `src/pacinghandler.cpp` | 20 | 9 | 69% |
| `src/h265rtpdepacketizer.cpp` | 21 | 9 | 70% |
| `src/dependencydescriptor.cpp` | 21 | 8 | 72% |
| `src/impl/wstransport.cpp` | 22 | 7 | 76% |
| `src/impl/iceudpmuxlistener.cpp` | 10 | 3 | 77% |
| `src/impl/logcounter.cpp` | 7 | 2 | 78% |
| `src/rtcpnackresponder.cpp` | 23 | 6 | 79% |
| `src/impl/pollservice.cpp` | 24 | 6 | 80% |
| `src/rtppacketizer.cpp` | 24 | 5 | 83% |
| `src/rtpdepacketizer.cpp` | 24 | 5 | 83% |
| `src/impl/peerconnection.cpp` | 25 | 5 | 83% |
| `src/plihandler.cpp` | 25 | 5 | 83% |
| `src/impl/datachannel.cpp` | 25 | 5 | 83% |
| `src/rembhandler.cpp` | 17 | 3 | 85% |
| `src/rtcpreceivingsession.cpp` | 24 | 4 | 86% |
| `src/peerconnection.cpp` | 25 | 4 | 86% |
| `src/impl/threadpool.cpp` | 25 | 4 | 86% |
| `src/video_layers_allocation.cpp` | 26 | 4 | 87% |
| `src/websocket.cpp` | 13 | 2 | 87% |
| `src/impl/utils.cpp` | 26 | 4 | 87% |
| `src/impl/httpproxytransport.cpp` | 20 | 3 | 87% |
| `src/track.cpp` | 16 | 2 | 89% |
| `src/impl/track.cpp` | 27 | 3 | 90% |
| `src/impl/transport.cpp` | 18 | 2 | 90% |
| `src/h264rtppacketizer.cpp` | 27 | 3 | 90% |
| `src/h265rtppacketizer.cpp` | 27 | 3 | 90% |
| `src/rtcpsrreporter.cpp` | 27 | 3 | 90% |
| `src/impl/websocketserver.cpp` | 18 | 2 | 90% |
| `src/impl/http.cpp` | 27 | 2 | 93% |
| `src/rtp.cpp` | 28 | 2 | 93% |
| `src/h265nalunit.cpp` | 28 | 2 | 93% |
| `src/nalunit.cpp` | 28 | 2 | 93% |
| `src/rtcpapphandler.cpp` | 14 | 1 | 93% |
| `src/impl/wshandshake.cpp` | 19 | 1 | 95% |
| `src/av1rtppacketizer.cpp` | 27 | 1 | 96% |
| `src/configuration.cpp` | 29 | 1 | 97% |
| `src/description.cpp` | 24 | 0 | 100% |
| `src/vp9rtppacketizer.cpp` | 30 | 0 | 100% |
| `src/vp8rtppacketizer.cpp` | 27 | 0 | 100% |
| `src/impl/processor.cpp` | 7 | 0 | 100% |
| `src/websocketserver.cpp` | 1 | 0 | 100% |
| `src/impl/channel.cpp` | 29 | 0 | 100% |
| `src/mediahandler.cpp` | 7 | 0 | 100% |
| `src/channel.cpp` | 6 | 0 | 100% |
| `src/message.cpp` | 11 | 0 | 100% |
| `src/datachannel.cpp` | 1 | 0 | 100% |
| `src/iceudpmuxlistener.cpp` | 1 | 0 | 100% |
