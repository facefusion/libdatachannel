# libdatachannel - C/C++ WebRTC network library

---

## Branch `next`

`next` is the 0.25.0 release, plus the upstream changes made since then, plus our PRs. Each of our PRs has its own
branch, based on `master`, that holds only the diff from `master` to that PR. The PR branch is merged into `next`.

Our PRs are cut by file: no source file is changed by two PRs, so they can be submitted together and merged upstream
in any order without updates. Each PR registers its tests in its own place in `test/main.cpp` and `CMakeLists.txt`,
and every pair of PR branches is checked with `git merge-tree` before submitting.

Release: [`v0.25.0`](https://github.com/paullouisageneau/libdatachannel/releases/tag/v0.25.0) (2026-11-29)

Base: `paullouisageneau/libdatachannel` `master` at `a782fe7d`

State: `proposal` (design open, waiting for the maintainer) → `planned` → `prepared` (branch ready, merged into `next`) → `submitted` (upstream PR open) → `merged`
(upstream).

---

### Third-party changes since 0.25.0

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

---

### Our PRs

The maintainer set the priorities on 2026-12-10: first the corrupted frames under packet loss (PR 1), then the issues
below, grouped by topic. Each PR fixes only the issues listed for it, with tests that fail without the fix.

| # | PR | Fixes | Owns | Branch | State | Risk | LOC |
|---|---|---|---|---|---|---|---|
| [#1689](https://github.com/paullouisageneau/libdatachannel/pull/1689) | Fix out-of-order frame delivery | | | `fix/ordered-flush` | merged | low | +177 −0 |
| [#1691](https://github.com/paullouisageneau/libdatachannel/pull/1691) | [Depacketizers](prs/01-depacketizers.md) (PR 1) | integration 5, 6, 7; unit 2, 3, 3a, 21, 51, 52; mutation M7 | `src/*rtpdepacketizer.cpp`, `include/rtc/rtpdepacketizer.hpp` | `pr/01-depacketizers` | merged | medium | +773 −21 |
| [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) | [Receive queue](prs/02-receive-queue.md) (PR 2) | unit 4: the receive queue blocks the pushing thread once it holds 1024 messages, and `close()` never stops the queue | `src/impl/datachannel.cpp`, `src/impl/websocket.cpp`, `test/receivequeue.cpp` | `pr/02-receive-queue` | submitted | low | +229 −0 |
| [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) | [C API](prs/03-capi.md) (PR 3) | integration 1: the media interceptor inverts its callback and crashes with several tracks; integration 2: `rtcCleanup()` deadlocks when objects are still alive; integration 3: use-after-free at process exit with live objects | `src/capi.cpp`, `test/capi_lifetime.cpp` | `pr/03-capi` | submitted | medium | +350 −24 |
| [#1712](https://github.com/paullouisageneau/libdatachannel/pull/1712) | [WebSocket](prs/04-websocket.md) (PR 4) | mutation M1: the 64-bit frame length is never validated; mutation M2: any `accept()` error other than EAGAIN stops the server; unit 5: the handshake buffer has no size limit and is re-parsed on every chunk; unit 16: misaligned length reads | `src/impl/wstransport.cpp`, `src/impl/tcpserver.cpp`, `src/impl/wshandshake.cpp`, `test/websocket_robustness.cpp` | `pr/04-websocket` | submitted | medium | +376 −6 |
| [#1713](https://github.com/paullouisageneau/libdatachannel/pull/1713) | [DTLS](prs/05-dtls.md) (PR 5) | integration 8: the DTLS transport loses track of its scheduled receives (all three TLS backends); GnuTLS busy loop while waiting for the peer | `src/impl/dtlstransport.cpp`, `src/impl/dtlstransport.hpp`, `test/dtls_loss.cpp` | `pr/05-dtls` | submitted | low | +347 −15 |
| [#1714](https://github.com/paullouisageneau/libdatachannel/pull/1714) | [RTP/RTCP parsing](prs/06-rtp-parsing.md) (PR 6) | unit 1: one SDES packet stalls the receive thread; SR/RR report blocks past the end of the packet | `src/rtp.cpp`, `test/rtcp_parsing.cpp` | `pr/06-rtp-parsing` | submitted | low | +294 −27 |
| 7 | [Jitter buffer](prs/07-jitter-buffer.md) | frames lost to reordering | new files only | `pr/07-jitter-buffer` | proposal | low | — |

Issue numbers refer to the QA reports on `qa/revamp-test-suite`: `BUGS-VIA-INTEGRATION.md`, `BUGS-VIA-UNIT-TESTS.md`
and `BUGS-VIA-MUTATION.md`.

Backlog, not requested by the maintainer and not scheduled: RTCP feedback handlers, packetizers and extension
writers, DataChannel and SCTP, callbacks and threading, signaling, configuration and SDP, the remaining transport
issues.

Risk: how likely the change is to break existing users. **High** means it changes threading, object lifetime or
what reaches the application, for example dropping incomplete frames or deleting tracks with their peer connection.
**Low** means it only rejects input that is invalid today.

Each PR is documented in `prs/NN-<topic>.md`: the PR message, a deep dive into the change, and the testing
structure.

LOC: `git diff --shortstat master...<branch>` for our PRs, filled in when the PR is prepared; for third-party
changes, the merge commit against its first parent.

---

[![License: MPL 2.0](https://img.shields.io/badge/License-MPL_2.0-blue.svg)](https://www.mozilla.org/en-US/MPL/2.0/)
[![Build with GnuTLS](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-gnutls.yml/badge.svg)](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-gnutls.yml)
[![Build with Mbed TLS](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-mbedtls.yml/badge.svg)](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-mbedtls.yml)
[![Build with OpenSSL](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-openssl.yml/badge.svg)](https://github.com/paullouisageneau/libdatachannel/actions/workflows/build-openssl.yml)

[![Packaging status](https://repology.org/badge/tiny-repos/libdatachannel.svg)](https://repology.org/project/libdatachannel/versions)
[![Latest packaged version](https://repology.org/badge/latest-versions/libdatachannel.svg)](https://repology.org/project/libdatachannel/versions)
[![Gitter](https://badges.gitter.im/libdatachannel/community.svg)](https://gitter.im/libdatachannel/community?utm_source=badge&utm_medium=badge&utm_campaign=pr-badge&utm_content=badge)
[![Discord](https://img.shields.io/discord/903257095539925006?logo=discord)](https://discord.gg/jXAP8jp3Nn)

libdatachannel is a standalone implementation of WebRTC Data Channels, WebRTC Media Transport, and WebSockets in C++ with C bindings for multiple platforms, including GNU/Linux, Android, FreeBSD, Apple macOS, iOS, and Microsoft Windows. WebRTC is a W3C and IETF standard enabling real-time peer-to-peer data and media exchange between two devices.

The library aims at being both straightforward and lightweight with minimal external dependencies, to enable direct connectivity between native applications and web browsers without the pain of importing Google's bloated [reference library](https://webrtc.googlesource.com/src/). The interface consists of somewhat simplified versions of the JavaScript WebRTC and WebSocket APIs present in browsers, in order to ease the design of cross-environment applications.

It can be compiled with multiple backends:
- The security layer can be provided through [GnuTLS](https://www.gnutls.org/), [Mbed TLS](https://www.trustedfirmware.org/projects/mbed-tls/), or [OpenSSL](https://www.openssl.org/).
- The connectivity for WebRTC can be provided through my ad-hoc ICE library [libjuice](https://github.com/paullouisageneau/libjuice) as submodule or through [libnice](https://github.com/libnice/libnice).

The WebRTC stack is fully compatible with browsers like Firefox and Chromium, see [Compatibility](#Compatibility) below. Additionally, code using Data Channels and WebSockets from the library may be compiled as is to WebAssembly for browsers with [datachannel-wasm](https://github.com/paullouisageneau/datachannel-wasm).

libdatachannel is licensed under MPL 2.0 since version 0.18, see [LICENSE](https://github.com/paullouisageneau/libdatachannel/blob/master/LICENSE) (previous versions were licensed under LGPLv2.1 or later).

libdatachannel is available on [AUR](https://aur.archlinux.org/packages/libdatachannel/), [vcpkg](https://vcpkg.io/en/getting-started), [conan](https://conan.io/center/recipes/libdatachannel), and [FreeBSD ports](https://www.freshports.org/www/libdatachannel). Bindings are available for [Rust](https://crates.io/crates/datachannel) and [Node.js](https://www.npmjs.com/package/node-datachannel).

Prebuilt Windows libraries (MSVC, x64, x86, and arm64) are attached to [releases](https://github.com/paullouisageneau/libdatachannel/releases), see [BUILDING.md](https://github.com/paullouisageneau/libdatachannel/blob/master/BUILDING.md#prebuilt-windows-libraries).

## Dependencies

- [GnuTLS](https://www.gnutls.org/), [Mbed TLS](https://www.trustedfirmware.org/projects/mbed-tls/), or [OpenSSL](https://www.openssl.org/)
- [usrsctp](https://github.com/sctplab/usrsctp) (as submodule by default)
- [plog](https://github.com/SergiusTheBest/plog) (as submodule by default)
- [libjuice](https://github.com/paullouisageneau/libjuice) (as submodule by default) or [libnice](https://nice.freedesktop.org/) as an ICE backend.
- [libsrtp](https://github.com/cisco/libsrtp) (as submodule by default) required if compiled with media support.
- [nlohmann JSON](https://github.com/nlohmann/json) (as submodule by default) required to build examples.

## Building

See [BUILDING.md](https://github.com/paullouisageneau/libdatachannel/blob/master/BUILDING.md) for building instructions.

## Contributing

See [CONTRIBUTING.md](https://github.com/paullouisageneau/libdatachannel/blob/master/CONTRIBUTING.md) for contribution guidelines.

## Examples

See [examples](https://github.com/paullouisageneau/libdatachannel/blob/master/examples/) for complete usage examples with signaling server (under MPL 2.0).

Additionally, you might want to have a look at the [C API documentation](https://github.com/paullouisageneau/libdatachannel/blob/master/DOC.md).

### Signal a PeerConnection

```cpp
#include "rtc/rtc.hpp"
```

```cpp
rtc::Configuration config;
config.iceServers.emplace_back("mystunserver.org:3478");

rtc::PeerConnection pc(config);

pc.onLocalDescription([](rtc::Description sdp) {
    // Send the SDP to the remote peer
    MY_SEND_DESCRIPTION_TO_REMOTE(std::string(sdp));
});

pc.onLocalCandidate([](rtc::Candidate candidate) {
    // Send the candidate to the remote peer
    MY_SEND_CANDIDATE_TO_REMOTE(candidate.candidate(), candidate.mid());
});

MY_ON_RECV_DESCRIPTION_FROM_REMOTE([&pc](std::string sdp) {
    pc.setRemoteDescription(rtc::Description(sdp));
});

MY_ON_RECV_CANDIDATE_FROM_REMOTE([&pc](std::string candidate, std::string mid) {
    pc.addRemoteCandidate(rtc::Candidate(candidate, mid));
});
```

### Observe the PeerConnection state

```cpp
pc.onStateChange([](rtc::PeerConnection::State state) {
    std::cout << "State: " << state << std::endl;
});

pc.onGatheringStateChange([](rtc::PeerConnection::GatheringState state) {
    std::cout << "Gathering state: " << state << std::endl;
});
```

### Create a DataChannel

```cpp
auto dc = pc.createDataChannel("test");

dc->onOpen([]() {
    std::cout << "Open" << std::endl;
});

dc->onMessage([](std::variant<rtc::binary, rtc::string> message) {
    if (std::holds_alternative<rtc::string>(message)) {
        std::cout << "Received: " << get<rtc::string>(message) << std::endl;
    }
});
```

### Receive a DataChannel

```cpp
std::shared_ptr<rtc::DataChannel> dc;
pc.onDataChannel([&dc](std::shared_ptr<rtc::DataChannel> incoming) {
    dc = incoming;
    dc->send("Hello world!");
});
```

### Open a WebSocket

```cpp
rtc::WebSocket ws;

ws.onOpen([]() {
    std::cout << "WebSocket open" << std::endl;
});

ws.onMessage([](std::variant<rtc::binary, rtc::string> message) {
    if (std::holds_alternative<rtc::string>(message)) {
        std::cout << "WebSocket received: " << std::get<rtc::string>(message) << std::endl;
    }
});

ws.open("wss://my.websocket/service");
```

## Compatibility

The library implements the following communication protocols:

### WebRTC Data Channels and Media Transport

WebRTC allows real-time data and media exchange between two devices through a Peer Connection (or RTCPeerConnection), a signaled peer-to-peer connection which can carry both Data Channels and media tracks. It is compatible with browsers Firefox, Chromium, and Safari, and other WebRTC libraries (see [webrtc-echoes](https://github.com/sipsorcery/webrtc-echoes)). Media transport is optional and can be disabled at compile time.

Protocol stack:
- SCTP-based Data Channels ([RFC8831](https://www.rfc-editor.org/rfc/rfc8831.html))
- SRTP-based Media Transport ([RFC8834](https://www.rfc-editor.org/rfc/rfc8834.html))
- DTLS/UDP ([RFC7350](https://www.rfc-editor.org/rfc/rfc7350.html) and [RFC8261](https://www.rfc-editor.org/rfc/rfc8261.html))
- ICE ([RFC8445](https://www.rfc-editor.org/rfc/rfc8445.html)) with STUN ([RFC8489](https://www.rfc-editor.org/rfc/rfc8489.html)) and its extension TURN ([RFC8656](https://www.rfc-editor.org/rfc/rfc8656.html))

Features:
- Full IPv6 support (as mandated by [RFC8835](https://www.rfc-editor.org/rfc/rfc8835.html))
- Trickle ICE ([RFC8838](https://www.rfc-editor.org/rfc/rfc8838.html))
- JSEP-compatible session establishment with SDP ([RFC8829](https://www.rfc-editor.org/rfc/rfc8829.html))
- SCTP over DTLS with SDP offer/answer ([RFC8841](https://www.rfc-editor.org/rfc/rfc8841.html))
- DTLS with ECDSA or RSA keys ([RFC8827](https://www.rfc-editor.org/rfc/rfc8827.html))
- SRTP and SRTCP key derivation from DTLS ([RFC5764](https://www.rfc-editor.org/rfc/rfc5764.html))
- Differentiated Services QoS ([RFC8837](https://www.rfc-editor.org/rfc/rfc8837.html)) where possible
- Multicast DNS candidates ([draft-ietf-rtcweb-mdns-ice-candidates-04](https://datatracker.ietf.org/doc/html/draft-ietf-rtcweb-mdns-ice-candidates-04))
- Multiplexing connections on a single UDP port with libjuice as ICE backend
- RTP retransmission (RTX) for video and audio tracks ([RFC4588](https://www.rfc-editor.org/rfc/rfc4588.html))

Note only SDP BUNDLE mode is supported for media multiplexing ([RFC8843](https://www.rfc-editor.org/rfc/rfc8843.html)). The behavior is equivalent to the JSEP bundle-only policy: the library always negotiates one unique network component, where SRTP media streams are multiplexed with SRTCP control packets ([RFC5761](https://www.rfc-editor.org/rfc/rfc5761.html)) and SCTP/DTLS data traffic ([RFC8261](https://www.rfc-editor.org/rfc/rfc8261.html)).

### WebSocket

WebSocket is the protocol of choice for WebRTC signaling. The support is optional and can be disabled at compile time.

Protocol stack:
- WebSocket protocol ([RFC6455](https://www.rfc-editor.org/rfc/rfc6455.html)), client and server side
- HTTP over TLS ([RFC2818](https://www.rfc-editor.org/rfc/rfc2818.html))

Features:
- IPv6 and IPv4/IPv6 dual-stack support
- Keepalive with ping/pong

## External resources
- Rust bindings for libdatachannel: [datachannel-rs](https://github.com/lerouxrgd/datachannel-rs)
- Node.js bindings for libdatachannel: [node-datachannel](https://github.com/murat-dogan/node-datachannel)
- Unity bindings for Windows 10 and Hololens: [datachannel-unity](https://github.com/hanseuljun/datachannel-unity)
- WebAssembly wrapper compatible with libdatachannel: [datachannel-wasm](https://github.com/paullouisageneau/datachannel-wasm)
- Lightweight STUN/TURN server: [Violet](https://github.com/paullouisageneau/violet)
- Native platform (Android/iOS/macOS) wrapper for libdatachannel: [datachannel-native](https://github.com/swarm-cloud/datachannel-native)

## Thanks

Thanks to [Streamr](https://streamr.network/), [Vagon](https://vagon.io/), [Shiguredo](https://github.com/shiguredo), [Deon Botha](https://github.com/dbotha), and [Michael Cho](https://github.com/micoolcho) for sponsoring this work!

