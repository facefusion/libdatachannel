# Branch `next`

This file describes our fork: its branches, our pull requests and the notes in `prs/`. The library itself is documented
in upstream's [README.md](README.md), which is unchanged here.

`next` is the 0.25.0 release plus the upstream changes made since then. Its source code is always identical to upstream
`master`. It adds only this file, the PR notes in `prs/` and `cmake/stamp.cmake`. A PR reaches `next` only by being
merged upstream: open PRs are never merged here.

| | |
|---|---|
| Release | [`v0.25.0`](https://github.com/paullouisageneau/libdatachannel/releases/tag/v0.25.0) (2026-11-29) |
| Base | `paullouisageneau/libdatachannel` `master` at `85bd5afd` (2026-12-29) |

## Branches

| Branch | Content | State |
|---|---|---|
| `master` | mirror of upstream `master` | |
| `next` | upstream `master`, this file, `prs/`, `cmake/stamp.cmake` | |
| `pr/02-receive-queue` | [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) | open, changes requested |
| `pr/03-capi` | [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) | open, changes requested |
| `pr/04-websocket` | [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) | open, changes requested |
| `pr/05-dtls` | [#1713](https://github.com/paullouisageneau/libdatachannel/pull/1713) | merged, no longer needed |
| `pr/06-rtp-parsing` | [#1714](https://github.com/paullouisageneau/libdatachannel/pull/1714) | merged, no longer needed |
| `qa/revamp-test-suite` | test suite and the QA reports | |
| `qa/rfc-test-stories` | RFC test stories | |

Each PR branch is based on `master` and holds only the diff from `master` to that PR. The three open ones merge into
`85bd5afd` and into each other without conflicts.

## Our PRs

The maintainer set the priorities on 2026-12-10: first the corrupted frames under packet loss (PR 1), then the issues
below, grouped by topic. Each PR fixes only the issues listed for it, with tests that fail without the fix. No source
file is changed by two PRs, so they can be merged upstream in any order.

State: `proposal` (design open, waiting for the maintainer) → `planned` → `prepared` (branch ready) → `submitted`
(upstream PR open) → `changes requested` → `merged` (upstream).

| # | PR | Fixes | Owns | Branch | State | Risk | LOC |
|---|---|---|---|---|---|---|---|
| [#1689](https://github.com/paullouisageneau/libdatachannel/pull/1689) | Fix out-of-order frame delivery | | | `fix/ordered-flush` | merged | low | +177 −0 |
| [#1691](https://github.com/paullouisageneau/libdatachannel/pull/1691) | [Depacketizers](prs/01-depacketizers.md) (PR 1) | integration 5, 6, 7; unit 2, 3, 3a, 21, 51, 52; mutation M7 | `src/*rtpdepacketizer.cpp`, `include/rtc/rtpdepacketizer.hpp` | `pr/01-depacketizers` | merged | medium | +773 −21 |
| [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) | [Receive queue](prs/02-receive-queue.md) (PR 2) | unit 4: the receive queue blocks the pushing thread once it holds 1024 messages, and `close()` never stops the queue | `src/impl/datachannel.cpp`, `src/impl/websocket.cpp`, `test/receivequeue.cpp` | `pr/02-receive-queue` | changes requested | low | +229 −0 |
| [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) | [C API](prs/03-capi.md) (PR 3) | integration 1: the media interceptor inverts its callback and crashes with several tracks; integration 2: `rtcCleanup()` deadlocks when objects are still alive; integration 3: use-after-free at process exit with live objects | `src/capi.cpp`, `test/capi_lifetime.cpp` | `pr/03-capi` | changes requested | medium | +350 −24 |
| [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) | [WebSocket](prs/04-websocket.md) (PR 4) | mutation M1: the 64-bit frame length is never validated; mutation M2: any `accept()` error other than EAGAIN stops the server; unit 5: the handshake buffer has no size limit and is re-parsed on every chunk; unit 16: misaligned length reads | `src/impl/wstransport.cpp`, `src/impl/tcpserver.cpp`, `src/impl/wshandshake.cpp`, `test/websocket_robustness.cpp` | `pr/04-websocket` | changes requested | medium | +376 −6 |
| [#1713](https://github.com/paullouisageneau/libdatachannel/pull/1713) | [DTLS](prs/05-dtls.md) (PR 5) | integration 8: the DTLS transport loses track of its scheduled receives (all three TLS backends); GnuTLS busy loop while waiting for the peer | `src/impl/dtlstransport.cpp`, `src/impl/dtlstransport.hpp`, `test/dtls_loss.cpp` | `pr/05-dtls` | merged | low | +347 −15 |
| [#1714](https://github.com/paullouisageneau/libdatachannel/pull/1714) | [RTP/RTCP parsing](prs/06-rtp-parsing.md) (PR 6) | unit 1: one SDES packet stalls the receive thread; SR/RR report blocks past the end of the packet | `src/rtp.cpp`, `test/rtcp_parsing.cpp` | `pr/06-rtp-parsing` | merged | low | +294 −27 |
| 7 | [Jitter buffer](prs/07-jitter-buffer.md) | frames lost to reordering | new files only | `pr/07-jitter-buffer` | proposal | low | — |

### Open review comments (2026-12-29)

| PR | The maintainer asks for |
|---|---|
| [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) | The DataChannel part is already fixed by [#1709](https://github.com/paullouisageneau/libdatachannel/pull/1709). In the WebSocket, `mRecvQueue.stop()` should move to `remoteClose()`, so that the last received messages are not dropped before a clean close. |
| [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) | The tests do not compile on Windows. Otherwise it looks good. |
| [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) | Use the `SEXXX` defines everywhere in `tcpserver.cpp`, handle the `accept()` errors the same way on every platform, and do not silently skip tests on Windows. |

## PR notes in `prs/`

Each PR is documented in `prs/NN-<topic>.md`: the PR message, a deep dive into the change, and the testing structure.
The directory with the same name holds its graphs, measurements, videos (`live/`) and test scripts (`e2e/`).

| Notes | Directory | PR | State |
|---|---|---|---|
| [01-depacketizers.md](prs/01-depacketizers.md) | [prs/01-depacketizers/](prs/01-depacketizers) | [#1691](https://github.com/paullouisageneau/libdatachannel/pull/1691) | merged |
| [02-receive-queue.md](prs/02-receive-queue.md) | [prs/02-receive-queue/](prs/02-receive-queue) | [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) | changes requested |
| [03-capi.md](prs/03-capi.md) | [prs/03-capi/](prs/03-capi) | [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) | changes requested |
| [04-websocket.md](prs/04-websocket.md) | [prs/04-websocket/](prs/04-websocket) | [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) | changes requested |
| [05-dtls.md](prs/05-dtls.md) | [prs/05-dtls/](prs/05-dtls) | [#1713](https://github.com/paullouisageneau/libdatachannel/pull/1713) | merged |
| [06-rtp-parsing.md](prs/06-rtp-parsing.md) | [prs/06-rtp-parsing/](prs/06-rtp-parsing) | [#1714](https://github.com/paullouisageneau/libdatachannel/pull/1714) | merged |
| [07-jitter-buffer.md](prs/07-jitter-buffer.md) | | | proposal |

Issue numbers refer to the QA reports on `qa/revamp-test-suite`: `BUGS-VIA-INTEGRATION.md`, `BUGS-VIA-UNIT-TESTS.md`
and `BUGS-VIA-MUTATION.md`.

Backlog, not requested by the maintainer and not scheduled: RTCP feedback handlers, packetizers and extension
writers, DataChannel and SCTP, callbacks and threading, signaling, configuration and SDP, the remaining transport
issues.

Risk: how likely the change is to break existing users. **High** means it changes threading, object lifetime or
what reaches the application, for example dropping incomplete frames or deleting tracks with their peer connection.
**Low** means it only rejects input that is invalid today.

LOC: `git diff --shortstat master...<branch>` for our PRs, filled in when the PR is prepared; for third-party
changes, the merge commit against its first parent.

## Third-party changes since 0.25.0

| # | PR | Author | State | Risk | LOC |
|---|---|---|---|---|---|
| [#1683](https://github.com/paullouisageneau/libdatachannel/pull/1683) | Fix SctpTransport::start() deadlock on a buffered remote INIT | Ekko-Labs | merged | low | +1 −1 |
| [#1685](https://github.com/paullouisageneau/libdatachannel/pull/1685) | Fix build with older libstdc++ versions | mertushka | merged | low | +1 −1 |
| [#1673](https://github.com/paullouisageneau/libdatachannel/pull/1673) | Generate certificate on waiting thread if not started | Nemirtingas | merged | medium | +193 −6 |
| `8daeb91b` | Update usrsctp | paullouisageneau | merged | medium | +1 −1 |
| [#1646](https://github.com/paullouisageneau/libdatachannel/pull/1646) | Let libnice resolve STUN and TURN hostnames asynchronously | KasperBasalte | merged | medium | +47 −12 |
| [#1688](https://github.com/paullouisageneau/libdatachannel/pull/1688) | Fix move on peek in WebSocket and Track | paullouisageneau | merged | low | +10 −12 |
| [#1702](https://github.com/paullouisageneau/libdatachannel/pull/1702) | Remove redundant sequence checks in depacketizers (follow-up to #1691) | paullouisageneau | merged | low | +13 −90 |
| [#1695](https://github.com/paullouisageneau/libdatachannel/pull/1695) | Synchronize stored callback assignment | sushrut007 | merged | low | +13 −3 |
| [#1694](https://github.com/paullouisageneau/libdatachannel/pull/1694) | Fix MSVC configuration handling in Boost.Build | jasminsehic | merged | low | +14 −4 |
| [#1681](https://github.com/paullouisageneau/libdatachannel/pull/1681) | Fix GnuTLS session failure when sending and receiving concurrently | aronrosenberg | merged | low | +27 −12 |
| [#1705](https://github.com/paullouisageneau/libdatachannel/pull/1705) | Fix quadratic parsing of rid attributes in remote descriptions | gubatron | merged | low | +78 −16 |
| [#1692](https://github.com/paullouisageneau/libdatachannel/pull/1692) | Fix race when closing transports during a buffered amount callback | pinhopro | merged | medium | +1 −1 |
| [#1709](https://github.com/paullouisageneau/libdatachannel/pull/1709) | Fix deadlock on close in DataChannel | szabolcsdombi | merged | low | +1 −0 |

## Build stamp

Our builds add [`cmake/stamp.cmake`](cmake/stamp.cmake), which makes `rtcGetBuildVersion()` return the version and
commit, for example `libdatachannel 0.25.0 @ 85bd5afd`. It is not part of any PR. Builds set the upstream commit with
`-DRTC_COMMIT=<commit>`.
