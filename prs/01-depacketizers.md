# PR 1: Depacketizers

| | |
|---|---|
| Branch | `pr/01-depacketizers` |
| Base | `master` at `976f5757` |
| State | prepared |
| Risk | medium: incomplete and malformed frames are dropped instead of delivered |
| Size | +799 −32 in 10 files: library +100 −32, tests +699 |
| Owns | `include/rtc/rtpdepacketizer.hpp`, `src/rtpdepacketizer.cpp`, `src/{av1,h264,h265,vp8,vp9}rtpdepacketizer.cpp`, `test/depacketizer.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, slot after the frame order tests) |
| Fixes | integration #5 #6 #7, unit #2 #3 #3a #21 #51 #52, mutation M7 |

Scope follows the maintainer's feedback: fix the corrupted frames under packet loss first, AV1 in particular. Reordering
and jitter are handled by an opt-in media handler in [PR 2](02-jitter-buffer.md), not in the depacketizer.

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting.

**Title:** Make video depacketizers robust to loss and malformed packets

**Body:**

The video depacketizers deliver broken frames as soon as a packet is lost:

- AV1 never checks sequence numbers, so a lost packet joins OBU fragments into a corrupt temporal unit.
- H264 and H265 deliver truncated or empty frames after a lost FU.
- One malformed packet (e.g. H264 NAL type 0) makes `reassemble()` throw, the buffer is never cleared, and the
  stream stops for good.

With this PR, `VideoRtpDepacketizer` only passes a frame to `reassemble()` when its sequence numbers are contiguous and
its last packet carries the marker bit, and an exception from `reassemble()` drops the frame instead of stopping the
stream. The codecs reject frames whose first packets were lost, which the base class cannot see. Also fixed:
wrap-aware sequence comparisons, RTP padding in audio, H265 NAL type 47, and AV1 LEB128 values longer than 4 bytes.

**Tests:** `test/depacketizer.cpp` runs every codec through its packetizer and depacketizer under 12 loss patterns and
16 kinds of malformed packets. Each delivered frame must be byte-identical to the one sent, and no undamaged frame may
be lost.

| Test | `master` | This PR |
|---|---|---|
| VP8 / VP9 under packet loss | pass | pass |
| AV1 under packet loss | **fail**: corrupted frames | pass |
| H264 / H265 under packet loss | **fail**: truncated and empty frames | pass |
| Opus under packet loss | pass | pass |
| VP8 / VP9 with malformed packets | pass | pass |
| AV1 with malformed packets | **fail**: padded LEB128 | pass |
| H264 with malformed packets | **fail**: exception, stream stops | pass |
| H265 with malformed packets | **fail**: valid NAL types dropped | pass |
| Opus with malformed packets | **fail**: padding passed to the decoder | pass |

7 of the 12 new tests fail on `master`, all pass with this PR, also under ASan and UBSan.

**Behaviour changes:**

- On a lossy link the application receives fewer frames, but no broken ones. A decoder that used to fail on a broken
  frame now skips it, so applications should request a keyframe after a gap.
- A frame without the marker bit on its last packet is dropped.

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

### After

The flush points stay the same: a timestamp change or the marker bit. What changes is what happens at a flush, in
`VideoRtpDepacketizer::flush()`:

1. **Completeness:** the frame is handed to `reassemble()` only if its sequence numbers are contiguous and its last
   packet carries the marker bit. Otherwise it is dropped. This one check covers a gap in the middle and a lost last
   packet for every codec.
2. **Exceptions:** `reassemble()` runs inside `try`. A malformed frame is logged and dropped, the buffer is cleared,
   and the next frame is handled normally.

The structure, the buffer and the class layout are unchanged: `flush()` is a new private non-virtual method.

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

### Known limitations

- **Leading whole units:** if the lost leading packets carried complete NAL units (H264/H265) or complete OBUs (AV1),
  for example an AUD, an SPS or a sequence header packetized on its own, the frame is delivered without them. RTP
  alone cannot detect this: neither codec has a frame-start bit. The Dependency Descriptor extension
  (`start_of_frame`) would allow it. Out of scope here.
- **Reordering across frames:** when the first packet of frame n+1 overtakes the last packet of frame n, both frames
  are flushed incomplete. On `master` they were delivered broken (AV1, H264, H265) or dropped (VP8, VP9); with this
  PR, both are dropped for every codec. Recovering them needs packets to be held back, which is what the opt-in jitter
  buffer in [PR 2](02-jitter-buffer.md) does.

### Smaller fixes

| Fix | Where | Before | After |
|---|---|---|---|
| Wrap-aware comparison | `h264`, `h265`, `vp8`, `vp9rtpdepacketizer.cpp` | `seq < nextSeqNumber`: after a loss at 65535, the packet with sequence number 0 is skipped | `int16_t(seq - nextSeqNumber)` |
| Audio padding | `RtpDepacketizer::incoming()` | padding bytes passed to the decoder | stripped; packets with invalid padding dropped |
| H265 NAL type 47 | `h265rtpdepacketizer.cpp` | `< 47` | `<= 47` (RFC 7798: 0 to 47 may be passed to the decoder) |
| AV1 LEB128 | `av1rtpdepacketizer.cpp` | at most 4 bytes, 32-bit | up to 8 bytes, 64-bit; bounds checked without overflow |
| Empty frames | `h264`, `h265rtpdepacketizer.cpp` | a frame with no NAL unit delivered as 0 bytes | not delivered |

### ABI

No change: the only addition to a public class is a private non-virtual method.

### End-to-end results

_Pending: the python-integration matrix is re-running on this build (`46ebcbb4`)._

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
  - AV1: two OBUs per temporal unit, each fragmented over two packets.
  - Opus: 120 bytes.
- Targets: patterns damage frames 5, 10, …, 40, so every damaged frame has clean frames around it.

### Loss matrix

In [`test/depacketizer.cpp`](../test/depacketizer.cpp): [`test_depacketizer_loss()`](../test/depacketizer.cpp#L364),
run once per codec by `test_depacketizer_loss_vp8()` … `test_depacketizer_loss_opus()`
([lines 663–668](../test/depacketizer.cpp#L663-L668)).

12 patterns × 6 codecs:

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

Checks:

1. Every delivered frame is byte-identical to the frame sent with its timestamp, and is delivered at most once.
2. Every frame not counted as damaged is delivered.

A depacketizer may drop a damaged frame, but never deliver a broken one or lose an intact one.

### Malformed packet matrix

In [`test/depacketizer.cpp`](../test/depacketizer.cpp): [`test_depacketizer_malformed()`](../test/depacketizer.cpp#L634),
run once per codec by `test_depacketizer_malformed_vp8()` … `test_depacketizer_malformed_opus()`
([lines 669–674](../test/depacketizer.cpp#L669-L674)).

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
| `master` | AV1 (corrupted frames), H264 and H265 (truncated and empty frames) fail | AV1 (LEB128), H264 (exception), H265 (types 1 and 47), Opus (padding) fail | 39 of 46 pass |
| this PR | pass | pass | 46 of 46 pass |
| this PR, Debug with ASan and UBSan | pass | pass | 46 of 46 pass, no reports |

Every fix has at least one check that fails without it.

### Run

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/tests
```

The 12 tests are named `<codec> depacketizer under packet loss` and `<codec> depacketizer with malformed packets`.
