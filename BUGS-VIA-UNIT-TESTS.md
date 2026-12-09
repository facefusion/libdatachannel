# Bugs found while writing the unit tests

Found while writing `test/unit/` (one test file per source file, run under AddressSanitizer and UndefinedBehaviorSanitizer).
Every bug has a reproducer test in the named test file, kept out of the build with `#if 0 // BUG: …` so the suite
stays green. To see one fail, change its `#if 0` to `#if 1` and run `unit-tests <Suite.name>`.

Line numbers refer to `master` at `90212bbd`. Severity: **critical** = remote crash, memory corruption or hang
from network input; **high** = memory-safety bug or stream loss reachable in normal use; **medium** = wrong results
or crashes from API misuse or configuration; **low** = wrong values with limited effect.

## Critical: reachable from a remote peer

| # | Where | Bug | Trigger | Reproducer |
|---|---|---|---|---|
| 1 | `src/rtp.cpp:534-588`, `src/impl/peerconnection.cpp:612` | `RtcpSdes::getChunk(i)` walks all earlier chunks, so `isValid()` / `chunksCount()` are O(n²); `dispatchMedia` calls `chunksCount()` once per loop iteration, which makes the total O(n³) | One ~64 KB RTCP SDES packet of 8000 empty chunks to a peer connection with more than one track: the receive thread stalls for hours (`isValid` 14 s, one `chunksCount` 28 s in a debug build) | `rtp.cpp` `RtcpSdes.chunksCount_maxSizedPacketIsFast` |
| 2 | `src/rtpdepacketizer.cpp:89-102` | When `reassemble()` throws, `mBuffer` is never cleared, so every later packet re-runs `reassemble` on the same buffer and throws again | One RTP packet with H264 NAL type 0 or 25–31, an oversized STAP-A, a 1-byte H265 payload, or the X bit without the 4-byte extension header: the video stream stops for good | `h264rtpdepacketizer.cpp` `H264RtpDepacketizer.reassemble_recoversAfterMalformedPacket`, `h265rtpdepacketizer.cpp` `…_recoversAfterMalformedPacket`; end to end `integration-tests MalformedRtp.H264_ZeroPayload` (BUGS-VIA-INTEGRATION.md #7) |
| 3 | `src/av1rtpdepacketizer.cpp` | `reassemble` never checks sequence numbers: OBU fragments on both sides of a lost packet are joined into one corrupt OBU, and a continuation fragment whose start was lost is parsed as a whole OBU | Y-flagged packet, next packet lost, Z-flagged packet; or the first packet of a frame lost; or the marker packet arriving before the one ahead of it. Confirmed end to end on an unpatched library: random loss, a burst, a lost first or middle packet and an early marker each corrupt every affected frame (BUGS-VIA-INTEGRATION.md #5 and the packet loss matrix) | `av1rtpdepacketizer.cpp` `AV1RtpDepacketizer.reassemble_lostMiddleFragment`; `integration-tests PacketLoss.AV1_*` |
| 3a | `src/h264rtpdepacketizer.cpp:48-136`, `src/h265rtpdepacketizer.cpp` | After a lost FU-A/FU fragment, `reassemble` keeps the part of the NAL unit already copied and returns the frame, even when it is empty | Any lost fragment: truncated frames; a lost first fragment: empty 0-byte frames; an early marker packet: a truncated frame plus the late packet as a second frame with the same timestamp (BUGS-VIA-INTEGRATION.md #6). The unit test `H264RtpDepacketizer.reassemble_fuALossDiscardsFollowingFragments` asserts the truncated output and must change with the fix | `integration-tests PacketLoss.H264_*`, `PacketLoss.H265_*` |
| 4 | `src/impl/datachannel.cpp:236`, `src/impl/websocket.cpp:200` | The receive queue blocks the pushing thread once it holds 1024 messages, and `close()` never stops the queue | The peer sends more than 1024 messages to a channel the application doesn't read, then the channel is closed: the SCTP receive thread stays blocked and the channel is never destroyed. The WebSocket variant blocks the shared poll thread (from reading the code, not run) | `impl/datachannel.cpp` `DataChannel.incoming_queueFullThenClose` |
| 5 | `src/impl/wstransport.cpp:122-133`, `src/impl/http.cpp` | The WebSocket handshake buffer has no size limit and is re-parsed from the start on every chunk | A client that never finishes its HTTP headers: unbounded memory and O(n²) CPU before any authentication (parser level only, medium confidence) | `impl/wshandshake.cpp` `WsHandshake.parseHttpRequest_hugeHeaders` (asserts current behaviour) |

## High

| # | Where | Bug | Trigger | Reproducer |
|---|---|---|---|---|
| 6 | `include/rtc/utils.hpp:64-99` (`synchronized_callback`), reached from `src/impl/datachannel.cpp:111`, `src/impl/channel.cpp:86`, `src/impl/peerconnection.cpp:392,1389-1391` | A callback that resets or replaces its own `synchronized_callback` destroys the lambda it is running; any capture read afterwards is freed memory | `dc->close()` inside `onMessage`; `pc->close()` from any PeerConnection callback before SCTP is up (for example on Failed); dropping the last `shared_ptr<PeerConnection>` inside `onStateChange`; `resetCallbacks()` inside a callback | `utils.cpp` `synchronized_callback.operator_call_resetInsideCallback`; `peerconnection.cpp` `PeerConnection.close_fromCallbackUsesCaptures`, `…destructor_fromCallbackUsesCaptures`, `…resetCallbacks_fromCallbackUsesCaptures`; `impl/datachannel.cpp` `DataChannel.close_fromMessageCallbackUsesCapture` |
| 7 | `src/dependencydescriptor.cpp:64-72,123` (`BitWriter::write`) | A write of 9 or more bits that ends exactly at the end of the buffer still reads and writes one byte past it | Every `RtpPacketizer` packet that carries the minimal 3-byte dependency descriptor (`src/rtppacketizer.cpp:149-150` sizes the buffer exactly) | `rtppacketizer.cpp` `RtpPacketizer.packetize_minimalDependencyDescriptor`; `dependencydescriptor.cpp` `BitWriter.write_endsAtBufferEnd`, `DependencyDescriptorWriter.writeTo_exactSizeBuffer` |
| 8 | `src/configuration.cpp:19-23` (`parse_url`) | Recursive `std::regex`: recursion depth grows with URL length | An ICE server URL of about 50 KB (20 KB under ASan) crashes the process with a stack overflow; a DoS for applications that take ICE server URLs from signaling | `configuration.cpp` `IceServer.constructor_veryLong` |
| 9 | `src/capi.cpp:316-339` | `MediaInterceptor::incoming()` never writes its result back (see BUGS-VIA-INTEGRATION.md #1) | `rtcSetMediaInterceptorCallback` on a connection receiving RTP: null dereference | `capi.cpp` `capi.rtcSetMediaInterceptorCallback_forwards` |
| 10 | `src/capi.cpp:129-148` | `rtcCleanup` deadlocks with live objects (see BUGS-VIA-INTEGRATION.md #2) | `rtcCleanup()` while a peer connection has a state callback | `capi.cpp` `capi.rtcCleanup_liveCallbacks` |
| 11 | `src/capi.cpp:28-46` | Static destruction order: `userPointerMap` and `mutex` are destroyed before `peerConnectionMap`, whose destructors fire callbacks (see BUGS-VIA-INTEGRATION.md #3) | Process exit with live peer connections: ASan heap-use-after-free in `getUserPointer` | at process exit only; reproduced through `test/integration/facefusion_client.py` |
| 12 | `src/impl/iceudpmuxlistener.cpp:57` | `stop()` from inside the listener's own callback makes libjuice free its registry while its thread still uses it | `IceUdpMuxListener::stop()` in the unhandled-STUN callback: ASan heap-use-after-free | `impl/iceudpmuxlistener.cpp` `IceUdpMuxListener.stop_fromCallback` |
| 13 | `src/impl/iceudpmuxlistener.cpp:27` | Exceptions from the user callback unwind into libjuice's C thread | A throwing `OnUnhandledStunRequest` callback: `std::terminate` | `iceudpmuxlistener.cpp` `IceUdpMuxListener.UnhandledStunRequestCallback_callbackThrows` |
| 14 | `src/impl/peerconnection.cpp:340-342,727-731,816-818` | A DataChannel created while SCTP is connecting is sent OPEN twice (once by `emplaceDataChannel`, again by the queued `openDataChannels()` because `isOpen()` is false until the ACK); the peer closes it as "already used stream" | `createDataChannel` while the connection is completing (seen happening naturally) | `impl/peerconnection.cpp` `PeerConnection.openDataChannels_pendingOpen` |
| 15 | `src/impl/peerconnection.cpp:340`, `src/impl/transport.cpp:93-94` | `assignDataChannels()` throws "Too many DataChannels" at SCTP connect; `Transport::changeState` swallows it, so `openDataChannels` is never scheduled | 513 channels created on the offerer before connecting: none of the 512 that got an id ever opens, and nothing reports an error | `impl/peerconnection.cpp` `PeerConnection.assignDataChannels_tooManyBeforeConnection` |
| 16 | `src/impl/wstransport.cpp:258,264,390` | 64-bit WebSocket lengths are read and written at a misaligned address | Any WebSocket message over 65535 bytes: UBSan abort; a fault on strict-alignment CPUs | `websocket.cpp` `WebSocket.send_largeMessages64BitLength` |
| 17 | `src/rtcpnackresponder.cpp:217`, `include/rtc/rtcpnackresponder.hpp:48` | The NACK history is a `shared_ptr` chain where each element owns the next, so destroying it recurses once per element; with `maxSize` above 65536 the map never reaches the limit, so nothing is evicted; a duplicate sequence number makes a NACK resend a stale packet and desynchronizes eviction | `rtcChainRtcpNackResponder(tr, 65000)`: stack overflow on destruction (20000 is fine); `maxSize > 65536`: unbounded growth | `rtcpnackresponder.cpp` `Storage.store_hugeMaxSizeBounded`, `Storage.store_duplicateSequenceNumber` |

## Medium

| # | Where | Bug | Reproducer |
|---|---|---|---|
| 18 | `src/rtp.cpp:601,608` | `RtcpRr::getReportBlock` subtracts 4 instead of 8 from the length: a block can extend 4 bytes past the packet (reached through `log()` and `getSSRC()`) | `rtp.cpp` `RtcpRr.getReportBlock_blockPastLength` |
| 19 | `src/rtp.cpp:391,398` | `RtcpSr::getReportBlock` subtracts 24 instead of 28: same 4-byte overread, reached through `sr->log()` in `RtcpReceivingSession` | `rtp.cpp` `RtcpSr.getReportBlock_blockPastLength` |
| 20 | `src/rtp.cpp:710` | `RtcpRemb::getBitrate` casts `pow(2, exp)` to `unsigned`: undefined for exp ≥ 32 (6 bits from the wire); large bitrates wrap, so the application is told 0 or a tiny bitrate | `rtp.cpp` `RtcpRemb.getBitrate_largeExponent`; `rembhandler.cpp` `RembHandler.incoming_hugeBitrate` |
| 21 | `src/h264rtpdepacketizer.cpp:51`, `src/h265rtpdepacketizer.cpp:50`, `src/vp8rtpdepacketizer.cpp:82`, `src/vp9rtpdepacketizer.cpp:97` | `seq < nextSeqNumber` is not wrap-aware: after a loss at 65535 the packet with sequence number 0 is skipped | `h264rtpdepacketizer.cpp` `H264RtpDepacketizer.reassemble_sequenceWraparoundWithLoss` |
| 22 | `src/av1rtppacketizer.cpp:86,96` | leb128 parsing shifts an `int` by up to 49 bits and passes the decoded length (up to 4 GiB) to `reserve()` | `av1rtppacketizer.cpp` `AV1RtpPacketizer.extractTemporalUnitObus_leb128Overflow` |
| 23 | `src/av1rtppacketizer.cpp:193` | The cached sequence header length is written as one leb128 byte (`size & 0x7F`): headers of 128 bytes or more produce corrupt packets | `av1rtppacketizer.cpp` `AV1RtpPacketizer.fragmentObu_sequenceHeaderOver127Bytes` |
| 24 | `src/rtcpreceivingsession.cpp:286` and sequence initialisation | Receiver reports put `uint16_t(mGreatestSeqNo)` (always 0) and the cycle count in the wrong fields; `initSeq` is never called, so a stream starting at seq 1000 reports ~1000 lost packets | `rtcpreceivingsession.cpp` `RtcpReceivingSession.pushRR_extendedHighestSequence`, `…pushRR_firstSequenceNotZero` |
| 25 | `src/nalunit.cpp:30-41`, `src/h265nalunit.cpp:32-35`, `src/av1rtppacketizer.cpp:205` | `generateFragments` computes the fragment size unchecked: `maxFragmentSize` ≤ 3 (H264), ≤ 5 (H265) or ≤ 1 (AV1) loops forever while allocating; > 65535 wraps and builds an iterator range past the payload | `nalunit.cpp` `NalUnit.generateFragments_tinyMaxSize`, `…_hugeMaxSize`; `h265nalunit.cpp` `H265NalUnit.generateFragments_tinyMaxSize`; `h264rtppacketizer.cpp` `H264RtpPacketizer.fragment_tinyMaxFragmentSize`; `av1rtppacketizer.cpp` `AV1RtpPacketizer.fragment_maxSizeOne` |
| 26 | `src/dependencydescriptor.cpp:41,118-123,155,388` | `BitWriter::write` does not mask the value (extra high bits overwrite earlier bits), its bounds check `mOffset + bits > mSize` overflows for huge `bits` (`writeNonSymmetric(v, 0)`), and `calculate_match` indexes `chainDiffs[i]` unchecked | `dependencydescriptor.cpp` `BitWriter.write_highBitsCorruptPreviousBits`, `BitWriter.write_hugeBitCount`, `DependencyDescriptorWriter.doWriteTo_missingChainDiffs` |
| 27 | `src/video_layers_allocation.cpp:150` | The temporal layer count is capped at 4 but every bitrate is still written | `video_layers_allocation.cpp` `VideoLayersAllocation.generate_tooManyTemporalLayers` |
| 28 | `src/impl/processor.hpp:59-70` | `enqueue()` blocks in `mTasks.push()` while holding `mMutex`, which the worker needs to pop: a size-limited `Processor` deadlocks (latent, nothing passes a limit today) | `impl/processor.cpp` `Processor.schedule_limitedQueueFull` |
| 29 | `src/impl/wshandshake.cpp:33-44,72-90` | Only header values are sanitized; host, path, protocols and header names can carry CR/LF: request header injection from an untrusted URL | `impl/wshandshake.cpp` `WsHandshake.constructor_rejectsInjection` |
| 30 | `src/impl/wshandshake.cpp:187,203` | Host and Sec-WebSocket-Key are moved out of the header map before it is stored: server-side `requestHeaders()` returns them empty | `impl/wshandshake.cpp` `WsHandshake.requestHeaders_hostAndKeyKept` |
| 31 | `src/configuration.cpp:21,74-77` | The URL regex excludes `:` from the host, so IPv6 literals (`stun:[::1]:3478`) are rejected and the bracket stripping can never work | `configuration.cpp` `IceServer.constructor_ipv6LiteralWithColons` |
| 32 | `src/capi.cpp:416,1746,1933` | NULL dereference: `rtcCreatePeerConnection(NULL)`, `rtcSetSsrcForType(..., NULL)`, `rtcSetSctpSettings(NULL)` | `capi.cpp` `capi.rtcCreatePeerConnection_nullConfig`, `capi.rtcSetSsrcForType_nullInit`, `capi.rtcSetSctpSettings_null` |
| 33 | `src/capi.cpp:1282-1287` | `rtcCreateOpaqueMessage` has no `wrap()`: a negative size throws `std::length_error` through the C ABI (terminates C and ctypes callers); NULL data with positive size crashes | `capi.cpp` `capi.rtcCreateOpaqueMessage_negativeSize` |
| 34 | `src/capi.cpp:924` | `std::abs(INT_MIN)` in `rtcReceiveMessage` | `capi.cpp` `capi.rtcReceiveMessage_intMinSize` |
| 35 | `src/capi.cpp:251-282` | Per-track RTP configs use `emplace`, so replacing a packetizer keeps the first config: timestamp helpers use the wrong clock rate (90000 instead of 48000) | `capi.cpp` `capi.rtcSetH264Packetizer_replaceConfig` |
| 36 | `src/capi.cpp:1894` | Accepted WebSocket gets `rtcSetUserPointer(wsserver, …)` instead of `(ws, …)`: its user pointer is NULL | `capi.cpp` `capi.rtcCreateWebSocketServer_clientInheritsUserPointer` |
| 37 | `src/capi.cpp:447-448` | `maxMessageSize` of -1 is cast to `size_t` although the header says `<= 0` means default: the SDP advertises the maximum | `capi.cpp` `capi.rtcCreatePeerConnection_negativeMaxMessageSize` |
| 38 | `src/capi.cpp:1580`, `src/rtcpnackresponder.cpp:187` | `rtcChainRtcpNackResponder(tr, 0)` is not validated and hits an `assert` (debug abort) | `capi.cpp` `capi.rtcChainRtcpNackResponder_zero` |
| 39 | `src/impl/peerconnection.cpp:714-715` | A manual DataChannel stream already in use is accepted; the new channel is never registered and never receives | `capi.cpp` `capi.rtcCreateDataChannelEx_duplicateStream` |
| 40 | `src/impl/peerconnection.cpp:774-775,789` | After a failed assignment, already assigned channels stay in the unassigned list: `createDataChannel` keeps throwing even after streams are freed | `impl/peerconnection.cpp` `PeerConnection.assignDataChannels_afterExhaustion` |
| 41 | `src/impl/peerconnection.cpp:792-824` | Closing a PeerConnection never closes data channels without a stream id: `onClosed` never fires | `peerconnection.cpp` `PeerConnection.destructor_closesUnassignedChannel` |
| 42 | `src/description.cpp:1019-1023` | `Media::removeSSRC` matches by string prefix (`removeSSRC(12)` also deletes SSRC 1234) and leaves the cname mapping and `msid` behind | `description.cpp` `Media.removeSSRC_prefixCollision` |
| 43 | `src/description.cpp:513-514` | `addRtx` throws "rtpmap not found" for a static payload type without `a=rtpmap` | `description.cpp` `Description.addRtx_staticPayloadTypeWithoutRtpMap` |
| 44 | `src/description.cpp:695-704` | The RFC 4566 `<port>/<count>` m-line form shifts every later field | `description.cpp` `Entry.constructor_portCount` |
| 45 | `src/candidate.cpp:237-239` | `Candidate::operator!=` compares only the foundation, so `a == b` and `a != b` can both be false | `candidate.cpp` `Candidate.operator_ne_isNegationOfEq` |
| 46 | `src/rtp.cpp:827` | `RtcpNack::addMissingPacket` with a duplicate sequence number shifts by -1 | `rtp.cpp` `RtcpNack.addMissingPacket_duplicate` |
| 47 | `src/rtp.cpp:452` | `RtcpSdesChunk::Size` truncates the word count to `uint8_t` for items over 1019 bytes | `rtp.cpp` `RtcpSdesChunk.Size_largeChunkWordCountTruncated` |
| 48 | `src/rtp.cpp:905-914` | `RtpRtx::copyTo` returns `totalSize` for a packet 2 bytes shorter and leaves the RTX SSRC in place | `rtp.cpp` `RtpRtx.copyTo_returnsNewSize` |
| 49 | `src/h264rtppacketizer.cpp:44,55`, `src/h265rtppacketizer.cpp:44,55` | Length-separator mode hits an `assert` on truncated input before the graceful "ignoring" branch (debug abort) | `h264rtppacketizer.cpp` `H264RtpPacketizer.splitFrame_lengthTruncated`, `h265rtppacketizer.cpp` `…_lengthTruncated` |
| 50 | `src/rtppacketizer.cpp:202` | `memcpy(dst, nullptr, 0)` for an empty payload (also via an H264 frame without start code) | `rtppacketizer.cpp` `RtpPacketizer.packetize_emptyPayload`, `h264rtppacketizer.cpp` `H264RtpPacketizer.splitFrame_noStartCode` |
| 60 | `src/impl/sctptransport.cpp:800-833` | Deprecated partial PPIDs (52, 54) resize the reassembly buffer to `mMaxMessageSize` unconditionally: a legacy peer's "abc" + "def" arrives as "abc" padded with zeros to 256 KiB, and "def" is lost | `impl/sctptransport.cpp` `SctpTransport.processData_partialString`, `processData_partialBinary` |
| 61 | `src/impl/tlstransport.cpp:813` | `SSL_shutdown()` output is never flushed, so `close_notify` is not sent and the peer cannot tell a clean close from a truncation | `impl/tlstransport.cpp` `TlsTransport.stop_sendsCloseNotify` |
| 62 | `src/impl/dtlssrtptransport.cpp` (`sendMedia`) | The DSCP the caller set is lost: the encrypted copy made by `make_message(size, orig)` resets it, so audio goes out marked as video (AF42 instead of EF) | `impl/dtlssrtptransport.cpp` `DtlsSrtpTransport.sendMedia_customDscp` |

## Low

| # | Where | Bug | Reproducer |
|---|---|---|---|
| 51 | `src/rtpdepacketizer.cpp:46` | Audio depacketizer passes RTP padding to the decoder | `rtpdepacketizer.cpp` `RtpDepacketizer.incoming_stripsPadding` |
| 52 | `src/h265rtpdepacketizer.cpp:132` | NAL type 47 dropped (`< 47`, RFC 7798 allows 0..47) | `h265rtpdepacketizer.cpp` `H265RtpDepacketizer.reassemble_type47Passed` |
| 53 | `src/plihandler.cpp:56` | The first FIR with sequence number 0 is ignored (map default is 0) | `plihandler.cpp` `PliHandler.incoming_firSequenceZero` |
| 54 | `src/rtcpreceivingsession.cpp:175` | The RTCP-typed RTP check compares the 7-bit payload type with 200/201: dead code | `rtcpreceivingsession.cpp` `RtcpReceivingSession.incoming_dropsRtcpTypedRtp` |
| 55 | `src/rtcpreceivingsession.cpp:81` | FIR support is never turned off by renegotiation | `rtcpreceivingsession.cpp` `RtcpReceivingSession.media_firFeedbackRemoved` |
| 56 | `src/rtcpsrreporter.cpp:55,64` | An SR is sent with RTP timestamp 0 when the batch had no RTP packet; header extension bytes are counted as payload octets | `rtcpsrreporter.cpp` `RtcpSrReporter.outgoing_noRtpPackets`, `…addToReport_extensionNotCounted` |
| 57 | `src/rtp.cpp:216` | A mid or rid longer than 16 bytes with id ≤ 14 is silently dropped from the one-byte extension | `rtppacketizer.cpp` `RtpPacketizer.packetize_longMid` |
| 58 | `src/capi.cpp:1086-1103` | `RTC_CODEC_G722` is missing from the default-mid switch: the track gets mid "video" | `capi.cpp` `capi.rtcAddTrackEx_g722DefaultMid` |

## Behaviour asserted as-is (questionable, no reproducer)

These pass in the suite with a comment, so a change in behaviour is noticed:

- Numbers in SDP, candidates and ICE/proxy URLs are not range checked: `sctp-port:70000` → 4464,
  `max-message-size:-1` → `SIZE_MAX`, `ssrc:4294967296` → 0, candidate port 70000 → 4464, URL port 65536 → 0,
  trailing garbage accepted (`96abc` → 96) (`description.cpp:88-95`, `candidate.cpp:172`, `configuration.cpp:84,142`).
- `a=fmtp:96` or `a=rtcp-fb` without a space: `npos + 1` wraps to 0 and the whole value becomes both payload type and
  parameter; `rtcp-fb` for an unknown payload type creates an empty `a=rtpmap:98 /0` (`description.cpp:1421-1443`).
- Every parse/generate round trip adds another `a=msid-semantic:WMS *` (`description.cpp:350`); a parsed `a=simulcast` is
  emitted twice (`description.cpp:865-880`).
- `IceServer(hostname, port)` leaves `relayType` uninitialized (`configuration.cpp:90-91`).
- `std::isxdigit` / `isspace` / `tolower` / `toupper` receive plain `char` from remote input (undefined for bytes ≥ 0x80)
  (`description.cpp:1730`, `utils.cpp:67`, `wshandshake.cpp:195,242`).
- HTTP header values keep tabs and trailing spaces (`http.cpp:49`): `Upgrade: websocket ` is rejected with 426.
- `RtpHeader::getBody(totalSize)` does not check the extension length; padding is never subtracted from the body size;
  RTCP accessors (`getReportBlock`, `getSSRCCount`, `getFciCount`, `dataSize`, `isValid`) trust the length field and
  take no buffer size (today's callers check the length first).
- The video depacketizer buffer grows until a marker bit or timestamp change, bounded only by 65536 sequence numbers;
  past 32768 distinct numbers its set comparator is no longer a strict weak ordering.
- `PliHandler` and `RembHandler` parse RTP (non-control) messages as RTCP.
- Local or remote pranswer goes straight to Stable; rolling back the first offer keeps it as the local description;
  `validateRemoteDescription` uses `||` so a removed media that is not inactive still counts as active
  (`src/peerconnection.cpp:120-129,214-233`, `src/impl/peerconnection.cpp:431-444,963`).
- A malformed DCEP OPEN leaves a stale entry in `mDataChannels`, so that stream id can't be reused
  (`src/impl/peerconnection.cpp:509-510`).
- `InitLogger(level, callback)` after an earlier `InitLogger(level)` logs to both the console and the callback
  (`global.cpp:41`).
- A Track drops frames when only `onMessage` is set and messages when only `onFrame` is set (`impl/track.cpp`).
- A WebSocket server truncates messages over its max size instead of rejecting them.
- `rtcSetUserPointer` on an id that does not exist yet stores it, and the map keeps growing; `rtcGetCNameForSsrc` returns
  0 for an unknown SSRC; a negative `rtcSetBufferedAmountLowThreshold` becomes `SIZE_MAX`.
- `LogCounter` keeps its report scheduled after destruction (the task binds the `shared_ptr`).
- `Certificate::FromString` / `FromFile` accept a key that doesn't match the certificate.
