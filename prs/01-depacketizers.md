# PR 1: Depacketizers

| | |
|---|---|
| Branch | `pr/01-depacketizers` |
| Base | `master` at `976f5757` |
| State | prepared |
| Risk | high: what reaches the application changes (incomplete frames are dropped, frames can wait for late packets) |
| Size | +926 −34 in 10 files: library +186 −34, tests +740 |
| Owns | `include/rtc/rtpdepacketizer.hpp`, `src/rtpdepacketizer.cpp`, `src/{av1,h264,h265,vp8,vp9}rtpdepacketizer.cpp`, `test/depacketizer.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, slot after the frame order tests) |
| Fixes | integration #5 #6 #7, unit #2 #3 #3a #21 #51 #52, mutation M7 |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: rewrite it as needed and fill in the disclosure before posting.

**Title:** Make video depacketizers robust to loss, reordering and malformed packets

**Body:**

The video depacketizers deliver broken frames to the application as soon as the network is less than perfect.

- AV1 never checks sequence numbers. When a packet is lost, the OBU fragments on both sides of the gap are joined
  into one corrupt OBU and delivered as a complete temporal unit.
- H264 and H265 deliver truncated frames after a lost FU, empty frames when the first FU is lost, and split a frame
  in two when the marker packet arrives early.
- `VideoRtpDepacketizer` flushes its buffer whenever the timestamp changes. One packet reordered across a frame
  boundary therefore costs two frames, for every codec including VP8 and VP9. Jitter alone, without any loss, is
  enough to trigger this.
- An exception from `reassemble()` leaves the buffer in place, so a single malformed packet (for example H264 NAL
  type 0) stops the stream until the track is recreated.

This PR changes `VideoRtpDepacketizer` to keep packets in a small reorder window across frames:

- A frame is delivered as soon as it is complete (contiguous sequence numbers ending with the marker bit) and
  directly follows the previous frame. On a clean link, nothing waits. The first frame of a stream waits for the
  next one, since its leading packets may still be in flight.
- A frame with a gap waits for the missing packets until a newer frame is complete. Then it is dropped, instead of
  being delivered broken.
- Late packets of frames already handled are discarded. A large jump back in sequence numbers restarts
  depacketization. The window is bounded to 4096 packets.
- An exception from `reassemble()` drops the frame and the stream continues.

The codec depacketizers detect what the base class cannot see, a frame whose first packets were lost:

- AV1 rejects a temporal unit starting with a continuation fragment or ending with an unfinished one.
- H264 and H265 reject a frame starting with a non-start FU and never deliver an empty frame.
- Sequence number comparisons in the H264, H265, VP8 and VP9 depacketizers are now wrap-aware.

Also fixed:

- The audio depacketizer passed RTP padding to the decoder; it is now stripped.
- H265 dropped NAL unit type 47, which RFC 7798 allows.
- AV1 read LEB128 values with at most 4 bytes; AV1 allows 8, including padded encodings.

**Tests**

`test/depacketizer.cpp` runs every codec (VP8, VP9, AV1, H264, H265, Opus) through its packetizer and depacketizer
under 15 loss and reordering patterns and 16 kinds of malformed packets. Run against `master`'s unpatched source,
9 of its 12 tests fail. With this PR, all pass.

| Test | `master` | This PR | What fails without the fix |
|---|---|---|---|
| VP8 under packet loss | fail | pass | jitter and reorder across frames lose intact frames |
| VP9 under packet loss | fail | pass | jitter and reorder across frames lose intact frames |
| AV1 under packet loss | fail | pass | corrupted frames on any loss and on an early marker; intact frames lost on jitter and reorder |
| H264 under packet loss | fail | pass | truncated, empty and duplicated frames; intact frames lost on jitter and reorder |
| H265 under packet loss | fail | pass | truncated, empty and duplicated frames; intact frames lost on jitter and reorder |
| AV1 with malformed packets | fail | pass | padded LEB128 sizes rejected |
| H264 with malformed packets | fail | pass | one packet with NAL type 0 throws and stops the stream for good |
| H265 with malformed packets | fail | pass | NAL unit type 47 dropped |
| Opus with malformed packets | fail | pass | RTP padding passed to the decoder |
| Opus under packet loss | pass | pass | (regression guard) |
| VP8 with malformed packets | pass | pass | (regression guard) |
| VP9 with malformed packets | pass | pass | (regression guard) |

Every fix in this PR has at least one check that fails without it. The three tests that pass on `master` cover
depacketizers that were not broken, so a fix in one codec cannot silently break another.

The behaviour changes to be aware of:

- An application now receives fewer frames on a lossy link, but never a broken one.
- A frame with a gap can be held for about one frame interval while late packets may still arrive, and the first
  frame of a stream waits for the next one.
- A decoder that used to fail on a broken frame, and so froze the picture, now gets no frame at all and decodes the
  following inter frames against a missing reference. In an end-to-end AV1 test at 2% loss, this showed as visible
  artifacts in 37 of 600 frames, where `master` froze instead. Freeze time was the same. Applications should request
  a keyframe (PLI) or hold the picture after a gap, as they already need to when whole frames are lost.

AI disclosure: _to be filled in by the contributor_

## 2. Deep dive

### Before: how frames were assembled

`VideoRtpDepacketizer::incoming()` kept one `std::set` of packets ordered by sequence number (wrap-aware). For each
packet:

1. If the buffer held packets with a different timestamp, it called `reassemble()` on the buffer and cleared it.
2. It inserted the packet.
3. If the packet had the marker bit, it called `reassemble()` and cleared the buffer.

Nothing checked that the buffer was complete. Each codec's `reassemble()` was responsible for that:

| Codec | Gap in the middle | First packet lost | Last packet lost | Exception |
|---|---|---|---|---|
| VP8, VP9 | detected (`continuousSequence`) | detected (S/B bit) | frame empty, not delivered | none |
| AV1 | **not checked**: fragments joined | **not checked**: continuation parsed as an OBU | frame without its tail when there are several OBUs | none |
| H264, H265 | rest of the NAL unit skipped, **frame delivered truncated** | **empty frame delivered** | **frame delivered truncated** | NAL type 0 or 25–31, bad STAP-A: **buffer never cleared, stream stops** |

The timestamp-change flush had a second effect, shared by every codec. When the first packet of frame n+1 overtakes
the last packet of frame n:

1. The packet of n+1 flushes frame n without its last packet, so frame n is incomplete.
2. The late packet of n then flushes the buffer holding the start of n+1, so frame n+1 is incomplete too.

On `master` the incomplete frames were delivered broken (AV1, H264, H265) or dropped (VP8, VP9). Either way, both
frames were lost.

### After: the reorder window

`mBuffer` now holds the packets of every frame that is not handled yet, in sequence order. `mNextSeqNumber` is the
sequence number right after the last frame that was delivered or dropped.

On each packet, `incoming()` does the following:

1. Drops it if it is behind `mNextSeqNumber` (a late packet of a frame already handled). If it is more than 1024
   behind, the sender restarted or jumped: the window is cleared and depacketization starts over.
2. Inserts it. Then it runs `process()` only if the packet has the marker bit, arrived out of order, or the window is
   full: a packet appended in order without the marker bit cannot complete a frame. This keeps the work per frame
   linear in its packets.

`process()` loops over the frame at the front of the window. A frame is the run of packets with the same timestamp,
up to and including the first packet with the marker bit (`frameEnd()`), so two frames that reuse a timestamp stay
apart.

- **Deliver:** the front frame is complete (`isComplete()`: contiguous, ends with the marker) and starts at
  `mNextSeqNumber`. It is moved out of the window (`take()`, which extracts the set nodes instead of copying them),
  reassembled, and `mNextSeqNumber` moves past it. This is the only path taken on a clean link, so nothing waits.
- **First frame:** with no previous frame, `mNextSeqNumber` is unset, so the first frame of a stream (and the first
  after a restart) cannot be known to start where it should. It waits like a frame after a gap. Otherwise, at stream
  start on a jittery link, the first keyframe could go out without parameter sets that are still in flight.
- **Wait:** otherwise, the missing packets may still arrive. The frame stays as long as no newer frame in the window
  is complete.
- **Give up:** once a newer frame is complete, packets missing before it are not expected anymore. Every frame before
  it is handled: a complete frame (whose leading packets may still be missing) goes to `reassemble()`, where the codec
  checks apply, and an incomplete frame is dropped. `mNextSeqNumber` moves to the newer frame, which is then
  delivered on the next iteration.
- **Bound:** if the window exceeds 4096 packets without a newer complete frame (for example a sender that never sets
  the marker bit), the front frame is given up.

`emit()` wraps `reassemble()` in a `try`/`catch`: a malformed frame is dropped and logged, and the window has already
moved on, so the next frame is unaffected.

What this costs:

| Situation | Latency | Frames lost |
|---|---|---|
| Stream start | the first frame waits for the next one (one frame interval) | none |
| Clean link | none | none |
| Reorder within a frame, or across frames, by less than a frame | until the late packet arrives | none |
| Real loss | until the next frame is complete (about one frame interval) | the damaged frame only |

### Why the codecs still check the start of a frame

The base class cannot tell "the first packets of this frame were lost" from "a whole frame was lost before it":
both show up as a sequence gap in front of a complete frame. Dropping every such frame would also drop the intact
keyframe that follows a lost frame, which is the frame the stream needs to recover. So the base class hands complete
frames with a leading gap to the codec, and the codec decides with what the payload tells it:

- **VP8:** the S bit and partition index of the first packet (unchanged).
- **VP9:** the B bit (unchanged).
- **AV1:** the Z bit. A temporal unit starting with a continuation, or ending with an unfinished fragment, is
  rejected.
- **H264, H265:** an FU without the start bit at the start of the frame is rejected.

### End-to-end results

Measured with the python-integration harness:
- **Setup:** two libdatachannel peers per build, connected through a UDP relay that impairs RTP only. VP8/VP9/AV1
  are encoded live with libvpx/libaom, H264/H265 are pre-encoded with x264/x265, and Opus is encoded with libopus.
  All video runs at 960x540, 30 fps and 2 Mbit/s.
- **Runs:** 300 frames per run and 2 seeds per cell, 126 runs per build, plus a latency pass of 150 runs.
- **Builds:** `master` `d3ac6c23` and this PR `73a67933`.
- **Fairness:** packet fate depends only on the seed and the RTP sequence number, so both builds see exactly the same
  packets dropped and delayed.
- **"Intact":** a frame delivered by `Track::onFrame` that is byte-identical to what was sent.

![Under 5% reorder, PR 1 delivers 100% of video frames intact](01-depacketizers/1-intact-reorder5.png)

![Intact frames under 20 ± 10 ms jitter](01-depacketizers/2-intact-jitter20.png)

![Corrupted frames delivered, per codec and condition](01-depacketizers/3-corrupted-frames.png)

![Freeze time with PLI on](01-depacketizers/4-freeze-time-pli.png)

![PLI count per 10 s](01-depacketizers/5-pli-count.png)

![Latency from Track::send to Track::onFrame](01-depacketizers/6-latency.png)

![AV1 frames per second under 20 ± 10 ms jitter](01-depacketizers/7-fps-timeline-av1-jitter.png)

![Live side-by-side: H264 under 20 ± 10 ms jitter](01-depacketizers/8-live-h264-jitter20.png)

In short:

| | `master` | This PR |
|---|---|---|
| Intact video frames, 5% reorder | 69–82% | 100% |
| Intact video frames, 20 ± 10 ms jitter | 7–19% | 88–96% |
| Corrupted frames delivered (AV1, H264, H265) | 8–226% of frames sent | 0 (3 single frames over all runs, see below) |
| Freeze time with PLI, 5% reorder / light jitter / heavy jitter | 4.2 / 4.2 / 2.8 s | 0.0 / 0.0 / 0.7 s |
| PLI per 10 s, 5% reorder / light jitter / heavy jitter | 26 / 25 / 22 | 0 / 0 / 9 |
| Freeze time and PLI under loss | equal | equal |
| Latency p50 / p95, clean link | 0.2 / 0.5 ms | 0.2 / 0.5 ms |
| Latency p50 / p95, 5% reorder | 0.2 / 2.4 ms | 0.3 / 7.3 ms (waits for late packets; `master` delivered those frames broken, so its intact-only numbers exclude them) |
| Latency p50 / p95, 20 ± 10 ms jitter | 30.6 / 39.9 ms | 33.0 / 43.5 ms |
| First frame of a stream | — | held 6–13 ms (live-encoded VP8/VP9/AV1), 29 ms (one frame interval, paced H264/H265) |
| CPU time of the libdatachannel threads per 10 s run (H264/H265) | 89–138 ms | 88–124 ms (no measurable difference) |

Live recordings of the side-by-side (`master` left, this PR right, identical packet schedule) are attached to the
pull request: AV1 under 5% reorder, AV1 and H264 under 20 ± 10 ms jitter, and AV1 under 2% loss with PLI off and
then on.

### Known limitation

If the lost leading packets carried complete NAL units (H264/H265) or complete OBUs (AV1), for example an AUD, an
SPS or a sequence header packetized on its own, and a newer frame completes before they arrive, the frame is
delivered without them. RTP alone cannot detect this: neither codec has a frame-start bit. The Dependency Descriptor
extension (`start_of_frame`) would allow it. That is out of scope here.

This holds even when the previous frame was delivered and ended with its marker. The missing packets can be the head
of the current frame, or a whole lost frame of one packet (a small P-frame or a temporal layer frame, common at low
bitrates and with SVC). RTP does not tell the two apart, because the timestamps of lost packets are unknown.
Dropping the frame in both cases would also drop a decodable frame after every whole-frame loss. End to end, the
python-integration test saw this in 1 frame of 300 under H264 loss, and the only part missing was the AUD.

### Window depth

The window gives up on a frame as soon as one newer frame is complete. A frame delayed by more than one frame
interval is therefore dropped, even though it would arrive intact. Under 20 ± 10 ms jitter at 30 fps, that was 5–12%
of frames end to end. It included the first keyframe of the stream in 2 of 3 VP8/VP9 runs, where a single-packet
frame 0 left the relay 25 ms after frame 1 and arrived after frames 1 and 2. In one H265 run, the same depth let
frame 0 out without its AUD. A delayed VPS or SPS would have made the first IDR undecodable.

A deeper window trades latency on real loss for robustness to jitter. Waiting for a complete frame at least ~50 ms
newer by RTP timestamp, instead of one frame newer, would cover these cases independent of the frame rate, at the
cost of up to ~50 ms instead of one frame interval on loss. Nothing changes on a clean link.

### Performance

Measured with a standalone benchmark against the built libraries (H264, depacketizer only, best of 7 runs, per
packet):

| Frames | `master` | This PR |
|---|---|---|
| 10 packets, in order | 0.22 µs | 0.31 µs |
| 300 packets (keyframe), in order | 0.35 µs | 0.44 µs |
| 10 packets, jitter | 0.21 µs | 0.33 µs |
| 300 packets, jitter | 0.35 µs | 0.65 µs |

The window costs about 0.1 µs per packet in order, and up to 0.3 µs under jitter with large frames, where every
late packet checks the frames in the window. A first version re-scanned the front frame on every packet, which took
3.1 µs per packet on keyframes. That is fixed by checking frames only when a packet can complete one. End to end,
the difference is not measurable (see above).

### Smaller fixes

| Fix | Where | Before | After |
|---|---|---|---|
| Wrap-aware comparison | `h264`, `h265`, `vp8`, `vp9rtpdepacketizer.cpp` | `seq < nextSeqNumber`: after a loss at 65535, the packet with sequence number 0 is skipped | `int16_t(seq - nextSeqNumber)` |
| Audio padding | `RtpDepacketizer::incoming()` | padding bytes passed to the decoder | stripped; packets with invalid padding dropped |
| H265 NAL type 47 | `h265rtpdepacketizer.cpp` | `< 47` | `<= 47` (RFC 7798: 0 to 47 may be passed to the decoder) |
| AV1 LEB128 | `av1rtpdepacketizer.cpp` | at most 4 bytes, 32-bit | up to 8 bytes, 64-bit; bounds checked without overflow |
| Empty frames | `h264`, `h265rtpdepacketizer.cpp` | a frame with no NAL unit delivered as 0 bytes | not delivered |

### ABI

`VideoRtpDepacketizer` gains a private member (`optional<uint16_t> mNextSeqNumber`) and private methods, so the
class layout changes. Applications that subclass it or allocate it inline need a rebuild. That is usual between
0.x minor releases.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/depacketizer.cpp`](../test/depacketizer.cpp) | all tests of this PR, in one file |
| `test/main.cpp` | 12 test registrations, after `DataChannel message delivery order` |
| `CMakeLists.txt` | `test/depacketizer.cpp` added to `TESTS_SOURCES` under `NOT NO_MEDIA` |

The tests use upstream's runner (`tests` binary, `Test(name, function)` in `main.cpp`). They need no network or
sockets: packets go straight from the packetizer through the pattern into the depacketizer, so every run is
deterministic (fixed seeds) and the 12 tests take well under a second.

### Pipeline

```
makeFrame(codec, i)  ->  packetizer  ->  pattern (drop / reorder / duplicate / damage)  ->  depacketizer  ->  checks
     50 frames          real RTP           per frame or whole stream                      one packet at a time
```

- Frames: 50 per run, timestamp `i * 3000` (video) or `i * 960` (Opus). Video frames are 3.5 KB, so 3 or more
  packets at the default fragment size.
  - H264/H265: one IDR / TRAIL_R NAL unit, with no zero bytes in the payload.
  - AV1: two OBUs per temporal unit, so fragments of both share a packet.
  - Opus: 120 bytes.
- Targets: patterns damage frames 5, 10, …, 40, so every damaged frame has clean frames around it.

### Loss and reordering matrix

In [`test/depacketizer.cpp`](../test/depacketizer.cpp): [`test_depacketizer_loss()`](../test/depacketizer.cpp#L401),
run once per codec by `test_depacketizer_loss_vp8()` … `test_depacketizer_loss_opus()`
([lines 704–709](../test/depacketizer.cpp#L704-L709)).

15 patterns × 6 codecs:

| Pattern | What happens | Counted as damage |
|---|---|---|
| none | control | no |
| random | 5% of packets dropped in frames 5–44 | yes |
| burst | last 2 packets of a frame and the first of the next dropped | yes (both frames) |
| first packet | first packet of a frame dropped | yes |
| middle packet | middle packet dropped | yes |
| last packet | marker packet dropped | yes |
| whole frame | every packet of a frame dropped | yes |
| reorder | first two packets of a frame swapped | no |
| early marker | last two packets swapped | yes |
| late frame | a frame delivered after the next one | yes |
| duplicate | a packet sent twice (video only; audio relies on SRTP replay protection) | no |
| loss at 65535 | the packet with sequence number 65535 dropped | yes |
| jitter | every packet delayed by 0–2 positions, across frame boundaries | no |
| reorder across frames | the first packet of a frame overtakes the last packet of the frame before | no |
| late stream start | the first packet of the stream arrives after the marker of its frame | no |

Checks:

1. Every delivered frame is byte-identical to the frame sent with its timestamp, and is delivered at most once.
2. Every frame not counted as damaged is delivered.

A depacketizer may drop a damaged frame, but never deliver a broken one or lose an intact one.

### Malformed packet matrix

In [`test/depacketizer.cpp`](../test/depacketizer.cpp): [`test_depacketizer_malformed()`](../test/depacketizer.cpp#L675),
run once per codec by `test_depacketizer_malformed_vp8()` … `test_depacketizer_malformed_opus()`
([lines 710–715](../test/depacketizer.cpp#L710-L715)).

16 kinds × 6 codecs, applied to one packet (the middle one) of each target frame, or to the stream:

- Header: cut to 8 bytes, cut to the header, X bit without an extension, padding length 255, CSRC count 15,
  version 1, payload type 127.
- Payload: random bytes, first byte inverted, all zeros, an extra marker bit on the first packet.
- Stream: no marker bit, timestamp 1.5 frames back, timestamp reused, sequence numbers jumping by 20000.
- Valid: 4 bytes of correct RTP padding (not damage).

Checks:

1. No exception escapes the depacketizer.
2. Every frame not damaged is delivered intact. Frames are matched by content, since stream anomalies change
   timestamps.
3. A frame that matches no sent frame only carries the timestamp of a damaged frame. For stream anomalies, where every
   payload byte is still valid, no frame may be corrupted at all.
4. No frame is delivered twice.

Hand-built packets cover what the packetizers never produce:

- AV1: an element length and an OBU size encoded as padded 5-byte LEB128 must give the OBU back intact.
- H265: single NAL unit packets of type 1 and 47 must be delivered, types 50 and 63 must not.

### Results

| Build | Loss matrix | Malformed matrix | Whole suite |
|---|---|---|---|
| `master` | every video codec fails (VP8 and VP9 on jitter and reorder across frames only) | AV1 (LEB128), H264 (exceptions), H265 (type 47), Opus (padding) fail | 37 of 46 pass |
| first PR 1 design (flush on timestamp change) | every video codec fails reorder across frames and jitter | pass | 37 of 46 pass |
| reorder window without the first-frame hold | every video codec fails late stream start | pass | 41 of 46 pass |
| this PR | pass | pass | 46 of 46 pass |

Every fix has at least one check that fails without it.

### End to end (python-integration)

The python-integration harness runs two libdatachannel peers through a UDP relay. The relay impairs RTP only, under clean,
2% loss, burst loss, 5% reorder, light jitter, jitter (20 ± 10 ms) and order-preserving jitter. It uses real
VP8/VP9/AV1 encoders and pre-encoded H264/H265, with and without PLI on a gap. Reports are in the python-integration
`.reports/pr-01-depacketizers/`, `.reports/next/` and `.reports/master/`.

Results are in [End-to-end results](#end-to-end-results). On the first design (flush on timestamp change), under
jitter, `master` delivered 307 AV1 frames, all malformed, and the first design delivered 46 of 300 intact. That
finding led to the reorder window.

### Run

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/tests
```

The 12 tests are named `<codec> depacketizer under packet loss` and `<codec> depacketizer with malformed packets`.
