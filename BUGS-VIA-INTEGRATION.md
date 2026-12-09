# Bugs found via integration with facefusion

facefusion (branch `v4`) drives libdatachannel from Python through ctypes: `facefusion/libraries/datachannel.py`
binds the C API, `facefusion/rtc.py` and `facefusion/apis/stream_manager.py` answer a browser's SDP offer with
recvonly/sendonly VP8, VP9 or AV1 video plus Opus tracks, receive frames through `rtcSetFrameCallback` and send
processed frames back with `rtcSendMessage`.

`test/integration/facefusion_client.py` replays that binding and call sequence verbatim (the server side) against a
second libdatachannel peer that plays the browser, then runs normal and unusual scenarios. `test/integration/capi_churn.cpp`
measures heap usage across many sessions with the same call pattern.

```
python3 test/integration/facefusion_client.py <build>/libdatachannel.so [scenario ...]
LD_PRELOAD="$(gcc -print-file-name=libasan.so) $(gcc -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0 \
  python3 test/integration/facefusion_client.py <asan build>/libdatachannel.so
```

Tested on Linux, OpenSSL, libjuice, against `master` at `90212bbd` (0.25.0 plus fork changes).

## Library bugs

### 1. The C API media interceptor crashes on the first packet (critical)

`src/capi.cpp:316-339`: `MediaInterceptor::incoming()` builds the filtered `result` vector but never writes it back
to `messages`. Every packet the callback lets through has been moved into `result`, so `messages` is left holding
null `message_ptr`s, which `PeerConnection::dispatchMedia` dereferences (`src/impl/peerconnection.cpp:574`).
Dropped packets are not dropped, and replacement messages from `rtcCreateOpaqueMessage` are discarded.

- Trigger: `rtcSetMediaInterceptorCallback` on any peer connection that receives RTP. With two or more tracks, the
  process gets SIGSEGV on the first packet; with one track, every packet is silently lost.
- Reproduce: scenarios `loss_vp8`, `reorder_vp8` (and the VP9/AV1 variants) segfault; unit reproducer
  `capi.rtcSetMediaInterceptorCallback_forwards` in `test/unit/capi.cpp`.
- Fix: `messages.swap(result);` at the end of `incoming()`. With that one line the scenarios run (see 5).

### 2. `rtcCleanup()` deadlocks when objects are still alive (high)

`src/capi.cpp:129-148`: `eraseAll()` clears the object maps while holding the global C API mutex. Dropping the last
reference to a peer connection closes it synchronously, which fires its state change callback; the C API wrapper of
that callback calls `getUserPointer()` (`src/capi.cpp:45`), which locks the same non-recursive mutex. The process
hangs forever. `DOC.md` says `rtcCleanup` destroys remaining objects, so this is the documented use.

- Trigger: `rtcCleanup()` while a peer connection with a state change callback still exists.
- Reproduce: scenario `cleanup_with_live_peers` (reports the deadlock after 20 s); unit reproducer
  `capi.rtcCleanup_liveCallbacks`. Stack: `rtcCleanup → eraseAll → ~PeerConnection → changeState(Closed) →
  synchronized_callback::call → getUserPointer → std::mutex::lock`.
- Fix: move the maps out under the lock and destroy them after releasing it.

### 3. Use-after-free at process exit with live peer connections (high for ctypes clients)

`src/capi.cpp:28-46`: the C API's global maps and mutex are static objects destroyed in reverse declaration order,
so `userPointerMap` and `mutex` are gone before `peerConnectionMap`. Destroying the remaining peer connections then
fires callbacks that read the freed `userPointerMap`.

- Trigger: exit the process without deleting every peer connection or calling `rtcCleanup()`. facefusion does
  exactly this on shutdown, and Python exits do not run user cleanup for objects held by daemon threads.
- Reproduce: connect a session, then `sys.exit(0)` with the ASan build: `AddressSanitizer: heap-use-after-free in
  getUserPointer src/capi.cpp:46`.
- Fix: bundle the maps and mutex in one leaked singleton (never destroyed), or clear them before exit.

### 4. Deleting a peer connection keeps its tracks alive (memory growth per session)

`src/capi.cpp:462-469`: `rtcDeletePeerConnection` closes and unregisters the peer connection only. Its tracks and
data channels stay in the C API maps with their media handler chains (packetizers, RTCP receiving sessions, SR
reporters, a NACK responder holding up to 512 sent packets) until `rtcDeleteTrack` / `rtcDeleteDataChannel` or
`rtcCleanup`. `DOC.md` does not say that tracks outlive their peer connection, and stale track ids keep accepting
calls (`rtcSetTrackRtpTimestamp` returns `RTC_ERR_SUCCESS` on a track of a deleted peer connection).

- facefusion never calls `rtcDeleteTrack`. `capi_churn` (200 sessions):
  - facefusion's pattern: heap grows **~177 KiB per session**, linearly, released only by `rtcCleanup`.
  - with `rtcDeleteTrack` for every track: ~15 KiB/session at first, flattening to ~1.5 KiB/session after
    800 sessions, all released by `rtcCleanup` (LeakSanitizer finds no unreachable leak). Most likely usrsctp's
    time-wait bookkeeping for closed associations, which is bounded by the session rate; not confirmed.
- Reproduce: scenario `tracks_after_delete` (4/4 tracks still registered), `churn` vs `churn_delete_tracks`.
- Fix options: delete a peer connection's tracks and data channels in `rtcDeletePeerConnection`, or document that
  they must be deleted separately. facefusion should call `rtcDeleteTrack` for each of its four tracks.

### 5. AV1 delivers corrupted frames under packet loss (high for facefusion)

With bug 1 patched in a scratch build, 5% random packet loss before facefusion's depacketizers gives:

| codec | frames delivered | corrupted |
|---|---|---|
| VP8 | 84/120 | 0 |
| VP9 | 84/120 | 0 |
| AV1 | 112/120 | **28** |

The AV1 depacketizer (`src/av1rtpdepacketizer.cpp`) never checks sequence numbers, so OBU fragments on both sides of
a lost packet are joined into one corrupt OBU and handed to the application as a complete frame (also found by the
unit tests: `AV1RtpDepacketizer.reassemble_lostMiddleFragment`). Reordering by one packet gives the same result.
facefusion chooses AV1 whenever the browser offers it, so on a lossy link its decoder is fed broken frames.

- Reproduce: scenarios `loss_av1`, `reorder_av1` against a build with the fix for bug 1, or without it
  `integration-tests PacketLoss.AV1_` (see "Packet loss matrix" below): random loss, a burst, a lost first or middle
  packet and an early marker packet all deliver corrupted frames.

How a frame gets corrupted, from `reassemble`:

1. Lost middle fragment: packet n ends with a fragment (Y bit), packet n+1 is lost, packet n+2 starts with a
   continuation (Z bit). `pendingFragment` collects the bytes of n and n+2 and emits them as one OBU with a new size
   field. In the matrix the first byte (OBU header) matches and everything after it differs.
2. Lost first packet: the first packet in the buffer has the Z bit, so its first element is the tail of an OBU whose
   header was lost. `pendingFragment` is empty, the tail is treated as a whole OBU and its first payload byte is read
   as the OBU header. In the matrix not even the first byte matches.
3. Early marker: the marker packet flushes the buffer while the packet ahead of it is still in flight (case 1), then
   the late packet starts a new buffer with the old timestamp.

A lost last packet did not corrupt anything in the matrix, because each test frame is a single OBU: the unfinished
fragment stays in `pendingFragment` and the frame comes out empty, so nothing is emitted. With several OBUs per frame,
as real encoders produce, the same loss should deliver a frame without its last OBU. This is not covered by a test yet.

Proposed fix (not compiled or run): drop the temporal unit on any gap, like VP8 and VP9.

```cpp
// AV1RtpDepacketizer::reassemble
uint16_t expectedSeqNumber = firstRtpHeader->seqNumber();

// The marker bit is set on the last packet of a temporal unit: without it the tail was lost
if (!reinterpret_cast<const RtpHeader *>((*buffer.rbegin())->data())->marker())
	return nullptr;

for (const auto &packet : buffer) {
	auto rtpHeader = reinterpret_cast<const RtpHeader *>(packet->data());
	if (rtpHeader->seqNumber() != expectedSeqNumber) // uint16_t arithmetic wraps at 65535
		return nullptr;
	expectedSeqNumber = rtpHeader->seqNumber() + 1;
	// ... existing code; the check must come before the `continue` for packets without payload

	if (isFirst && zBit && pendingFragment.empty())
		return nullptr; // continuation whose start was lost
	// ...
}

if (!pendingFragment.empty())
	return nullptr; // last fragment never completed
```

Enabling `AV1RtpDepacketizer.reassemble_lostMiddleFragment` and the five disabled `PacketLoss.AV1_*` tests verifies it.

### 6. H264 and H265 deliver truncated and empty frames under packet loss (high)

`src/h264rtpdepacketizer.cpp:48-136`, `src/h265rtpdepacketizer.cpp` (same structure): when an FU-A/FU fragment is
lost, `reassemble` stops appending the rest of that NAL unit but keeps the part already copied into the frame, and
returns the frame even when it ends up empty. The application receives:

| Lost or reordered packet | Delivered frame |
|---|---|
| a middle or later fragment | the frame cut off at the loss (2,335 of 3,505 bytes) |
| the last fragment (marker) | the frame without its tail, flushed when the next timestamp arrives |
| the first fragment, or sequence number 65535 at wraparound | an empty frame (0 bytes) |
| the marker packet arriving before the one ahead of it | the truncated frame, then the late packet alone as a second frame with the same timestamp |

A truncated slice NAL unit is undecodable, and nothing tells the application it is incomplete. The unit test
`H264RtpDepacketizer.reassemble_fuALossDiscardsFollowingFragments` asserts this output (a cut-off `0x65 0x01` NAL
unit) and should be changed with the fix.

- Reproduce: `integration-tests PacketLoss.H264_` and `PacketLoss.H265_` (7 patterns each, disabled as `#if 0 // BUG`).
- Fix: drop the whole frame when the sequence has a gap or the last packet lacks the marker bit, as the VP8 and VP9
  depacketizers do; never return an empty frame. The early-marker case needs the same marker check in the base
  `VideoRtpDepacketizer`, so a lone late packet is not emitted as a frame.

### 7. One malformed packet stops an H264 stream for good (critical, end-to-end confirmation of unit bug 2)

`MalformedRtp.H264_ZeroPayload` and `MalformedRtp.H264_CsrcOverflow`: a single authenticated RTP packet whose payload
starts with NAL type 0 (a zeroed payload, or a CSRC count of 15 that shifts the payload start) makes
`H264RtpDepacketizer::reassemble` throw. `VideoRtpDepacketizer` never clears its buffer after the exception
(`src/rtpdepacketizer.cpp:89-102`), so every later packet re-runs the same failing reassembly: 29 to 37 of the
remaining 44 frames never arrive and the track stays dead until it is recreated. Any peer can send this, and so can
a buggy encoder. H265 survives the same packets because NAL type 0 is valid there.

### 8. The OpenSSL DTLS transport loses track of its scheduled receives (medium)

`src/impl/dtlstransport.cpp:32-42, 947, 1034-1060`: `enqueueRecv()` counts pending `doRecv` tasks in
`mPendingRecvCount` and skips enqueueing while one is pending. `handleTimeout()` also schedules `doRecv` for the
retransmission timer, but without incrementing the counter, while `doRecv` always decrements it. After the first
timer the counter is negative for the rest of the connection, so:

- coalescing never happens again: every incoming DTLS record queues its own thread pool task;
- during the handshake each of those `doRecv` calls ends in `handleTimeout()`, which arms another retransmission timer.
  Timer chains pile up with every handshake packet received; the verbose log of a lossy handshake shows 8 timers
  re-armed within the same millisecond.

DTLS still retransmits correctly (OpenSSL only resends when its own timer expired), so the visible cost is CPU and
thread pool load. Whether it plays a part in 9 is not established. Fix: increment `mPendingRecvCount` before
scheduling the timer, or keep timers out of the counter and track a single armed timer.

### 9. Lossy handshakes can end half-open (unconfirmed)

Seen but not yet reproduced reliably:

- With 20% loss and 10% duplication from the start, one peer finished the DTLS handshake (Connected, SCTP started)
  while the other retransmitted until "Handshake timeout" (Failed) in 1 of 3 runs. The connected peer is only told
  when ICE consent fails.
- With half of one direction lost from the start, the connection opened or failed within 33 s in 8 of 9 runs; once it
  had done neither after 45 s.

`Network.connect_extremeLoss_reportsOutcome` (passes in the normal case) checks the outcome is reported within 45 s.
DTLS itself behaves as specified under such loss: it retransmits after 1, 2, 4, 8 and 16 s and fails the handshake
after about 31 s.

## Packet loss matrix

`test/integration/packet_loss.cpp` (target `datachannel-integration-tests`, binary `integration-tests`) streams 50
frames over loopback for every codec while a media handler on the sending side drops, reorders or duplicates RTP
packets. It does not use the media interceptor, so it runs on an unpatched library. Each test checks that every
delivered frame is byte-identical to the sent one, that no frame is delivered twice, and that every frame the pattern
did not touch arrives.

| Codec | None | Random 5% | Burst | First | Middle | Last | Whole frame | Reorder in frame | Early marker | Frame late | Duplicate | Loss at 65535 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| VP8 | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass |
| VP9 | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass | pass |
| AV1 | pass | **3 corrupt** | **8** | **8** | **8** | pass | pass | pass | **8** | pass | pass | pass |
| H264 | pass | **6 corrupt** | **16** | **8 empty** | **8 truncated** | **8 truncated** | pass | pass | **16** | pass | pass | **1 empty** |
| H265 | pass | **6 corrupt** | **16** | **8 empty** | **8 truncated** | **8 truncated** | pass | pass | **16** | pass | pass | **1 empty** |
| Opus | pass | pass | pass | n/a | n/a | n/a | pass | n/a | n/a | pass | pass | pass |

48 tests pass, 3 runs out of 3 under ASan and UBSan; the 19 failing ones are disabled as bug reproducers. Bug 21 of
`BUGS-VIA-UNIT-TESTS.md` (sequence comparison not wrap-aware) is not visible here: the packet after 65535 belongs to
the frame that is already damaged.

## Malformed RTP matrix

`test/integration/malformed_rtp.cpp`: a handler after the sender's packetizer damages one packet of every fifth frame,
or the stream itself, before SRTP, so the receiver authenticates the damage like traffic from a broken or malicious
peer. 15 kinds of damage for each of the 6 codecs:

- headers: cut to 8 bytes, empty payload, X bit without an extension, padding length 255, CSRC count 15, RTP
  version 1, payload type 127;
- payloads: random bytes, inverted first byte (codec descriptor), all zeros, an extra marker bit splitting a frame;
- stream: marker bit missing, timestamp going backwards, timestamp reused, sequence numbers jumping by 20000.

The checks: no crash or sanitizer report, every undamaged frame arrives intact (the stream recovers), corrupted frames
only ever carry a damaged frame's timestamp, and stream anomalies corrupt nothing. 88 of 90 pass; the two failures are
bug 7. No sanitizer report in any case.

## Weak networks

`test/integration/network_conditions.cpp` puts a UDP relay between the two peers (candidates are rewritten to point
at it), so every ICE, DTLS, SCTP, RTP and RTCP packet crosses an impaired path: latency, jitter, random and
Gilbert-Elliott burst loss, duplication, a bandwidth limit with a finite router queue (tail drop), a path MTU,
blackouts, asymmetric conditions and a NAT rebinding.

What held up (38 tests, all passing):

- Connecting at 600 ms round trip, at 20% loss, under burst loss, at 32 kbit/s, with 30% duplication, with 50 ms
  jitter, and on a 1000-byte path MTU (with `Configuration::mtu` set, 64 KB messages also arrive; without it, small
  messages still work).
- Reliable data channels stay exact and in order over a mobile-like link (60 ms, 20 ms jitter, 2% loss), 15% loss,
  5% loss with 256 KB messages, duplication plus reordering, a 512 kbit/s bottleneck with a shallow queue, and 50% loss
  of the return path.
- An unreliable channel (`maxRetransmits = 0`) at 20% loss and 10% duplication delivers about 80% of the messages,
  never duplicated, reordered or corrupted.
- A 3 s blackout: the connection survives and messages sent during it arrive afterwards. A permanent blackout is
  reported as disconnected or failed within ICE consent freshness. A NAT rebinding either recovers or is reported.
  Closing during a blackout returns at once.
- Media over mobile, jittery (20 ms ± 25 ms), congested (400 kbit/s), bursty and 0.6 s outage links: VP8, VP9 and
  Opus never deliver a corrupted or duplicated frame and recover fully once the link is clean.

What did not: AV1, H264 and H265 deliver corrupted frames under every condition except the outage (12 tests, disabled
as bugs 5 and 6). **Jitter alone, with no loss at all, is enough:** 25 ms of jitter reorders packets inside a frame,
and the marker packet arriving early flushes an incomplete frame. On Wi-Fi this is the normal case, so for AV1 users
such as facefusion bug 5 matters even on links without packet loss.

## facefusion integration issues (client side)

| # | Where (facefusion `v4`) | Issue | Effect |
|---|---|---|---|
| A | `apis/stream_manager.py`, `rtc.py` | Deletes only the peer connection, never the four tracks | Memory grows ~177 KiB per stream session (bug 4) |
| B | shutdown | No `rtcCleanup()` before exit, peers may still exist | Use-after-free at exit (bug 3); after bug 2 is fixed `rtcCleanup()` is the safe way out |
| C | `rtc.py:create_*_track_init` | mids `0`-`3` are hardcoded instead of taken from the offer | A browser that numbers transceivers differently gets an answer whose tracks never open or never receive frames, with no error: mids `1,0,3,2` → open, 0 frames; `video0…` → never open |
| D | `rtc.py:get_payload_type` | `if payload_type_total:` treats negative error codes as success | Harmless today (reads a zeroed buffer), but `RTC_ERR_TOO_SMALL` with more than 16 payload types turns into "codec not offered" |
| E | `rtc.py:add_*_track` | Passes a `rtcPacketizerInit` to `rtcSetVP8Depacketizer`, `rtcSetVP9Depacketizer`, `rtcSetOpusDepacketizer`, which take no such argument | Ignored by the C ABI; misleading |
| F | `apis/stream_event.py:dispatch_frame` | Reads the frame timestamp as a `uint32` at offset 0 of `rtcFrameInfo` | Correct for the current layout only; breaks silently if a field is ever added in front |
| G | receive chain | No NACK generator on the receiving side (libdatachannel only has the sender-side responder) | Any lost packet loses the whole frame; with the ASan build a 4 MB frame was lost on loopback |

Suggested facefusion changes for A, B and D (sketch against `v4`):

```python
# rtc.py
def delete_peer(rtc_peer : RtcPeer) -> None:
	datachannel_library = datachannel_module.create_static_library()
	peer_connection = rtc_peer.get('peer_connection')

	if peer_connection:
		datachannel_library.rtcDeletePeerConnection(peer_connection)

		for media in ('video', 'audio'):
			if rtc_peer.get(media):
				datachannel_library.rtcDeleteTrack(rtc_peer.get(media).get('sender_track'))
				datachannel_library.rtcDeleteTrack(rtc_peer.get(media).get('receiver_track'))


def get_payload_type(sdp_offer : SdpOffer, codec : AudioCodec | VideoCodec) -> int:
	...
	if payload_type_total > 0:
		return payload_type_buffer[0]
	return 0

# on shutdown, once every peer is deleted (and after bug 2 is fixed even with peers alive)
datachannel_module.create_static_library().rtcCleanup()
```

## What held up

All on the release build and repeated against the ASan/UBSan build with no sanitizer report:

- `happy_vp8`, `happy_vp9`, `happy_av1`: 60/60 frames each way with Opus alongside, exact content and timestamps,
  in order; echo back from the server works.
- `garbage_offers`: 1500 randomly mutated browser offers through facefusion's `negotiate_video` (deleted lines,
  truncation, huge and negative numbers, NUL bytes, 5 KB tokens): no crash, no hang.
- `teardown_mid_stream`: deleting the peer connection while both sides stream from other threads; stale ids then
  return errors instead of crashing.
- `receive_event_race`: swapping the frame callback 30 times while frames arrive.
- `delete_from_callback`: `rtcDeletePeerConnection` from inside the peer connection's own frame callback returns.
- `frame_sizes_*`: 1 B to 4 MB frames, including MTU boundaries, for VP8 and AV1.
- `timestamp_wrap`: timestamps across 2^32 arrive unchanged.
- `remb_after_delete`: REMB reaches facefusion's handler and never fires after the peer connection is deleted.
- `parallel_peers`: 8 concurrent sessions, 30/30 frames each.
- `churn`: no thread or file descriptor growth across 300 sessions.
- `answer_buffer`: facefusion's answer is ~1.4 KB, well inside its 8192-byte buffer.
