# PR 2: Jitter buffer (proposal)

| | |
|---|---|
| Branch | `pr/02-jitter-buffer` (not created yet) |
| Base | `master` |
| State | proposal: no code yet, waiting for the maintainer's direction |
| Risk | low as opt-in: nothing changes unless the application adds it |
| Size | — |
| Owns | new files only: `include/rtc/rtpjitterbuffer.hpp`, `src/rtpjitterbuffer.cpp`, `test/jitterbuffer.cpp` |
| Shares | `include/rtc/rtc.hpp`, `CMakeLists.txt`, `test/main.cpp` (one registration each) |

## Why

The depacketizers assemble frames from packets in the order they arrive. When the network reorders or delays
packets, frames break:

- When the first packet of frame n+1 overtakes the last packet of frame n, both frames are lost. On `master` they
  are delivered broken (AV1, H264, H265) or dropped (VP8, VP9). With [PR 1](01-depacketizers.md), they are dropped for
  every codec.
- Under 5% reorder, 18–31% of the video frames are lost this way, depending on the codec, on `master` and with
  PR 1 alike (python-integration harness, 300 frames per run). Audio is not affected: every packet is a frame.

Getting those frames back needs packets to be held back for a while. Holding them costs latency, so the maintainer
wants it outside the depacketizer, as something the application chooses.

## What a jitter buffer does

A jitter buffer turns packets arriving at irregular times and out of order into a steady, ordered stream, at the cost
of a fixed, bounded delay:

1. **Ordering:** packets are held per SSRC and released in sequence order. Duplicates and packets arriving after
   their slot was released are dropped.
2. **Measuring jitter:** the interarrival jitter is estimated from arrival times and RTP timestamps, as in RFC 3550
   (A.8).
3. **Playout delay:** each frame gets a playout time: its RTP timestamp mapped to the local clock, plus a target
   delay. The target delay adapts to the measured jitter (for example, a multiple of it), within a configurable
   minimum and maximum.
4. **Release on time:** a frame is released when its playout time has come, driven by a timer, not by the arrival of
   the next packet. A frame still missing packets at its playout time is skipped, or released incomplete for the
   depacketizer to drop.
5. **Recovery:** a large sequence or timestamp jump, or a long silence, resets the buffer instead of stalling it.
6. **Retransmission:** with NACK and RTX, the target delay can leave room for a retransmitted packet to arrive
   before the frame is due.

On a clean, regular link the buffer still adds its minimum delay; that is the price of a steady output.

## Open design question for the maintainer

Media handlers process incoming packets synchronously: `incoming()` can only return packets while it is handling
newly arrived ones. A jitter buffer has to release packets when their playout time comes, even when nothing new
arrives. The options:

| Option | How | Trade-off |
|---|---|---|
| A. Media handler with a timer | Add a way for a handler to inject incoming messages later, for example a callback set by the track. The jitter buffer schedules its releases on the thread pool. | Fits "another media handler"; needs a small extension of the `MediaHandler` API. |
| B. Media handler without a timer | Release only when a newer packet arrives, with deadlines by RTP timestamp. | No API change, but not a real jitter buffer: no steady output, and a held frame waits for the next packet. |
| C. Frame-level buffer in the application | The library only delivers frames as they complete; the application buffers and paces them. | No library change; every application implements it again. |

The maintainer said it should be another media handler, so option A is the likely fit. Nothing is implemented until
the answer is in.

## Testing plan

The same structure as PR 1: unit tests without network, plus end-to-end measurements.

- **Unit tests, `test/jitterbuffer.cpp`:** a simulated clock drives arrivals and the timer, so every run is
  deterministic.
  - In order, regular arrivals: every packet released after exactly the target delay.
  - Reordering and jitter below the delay: every frame released complete and in order.
  - A lost packet: the frame is released at its playout time without it, and the next frames are not delayed.
  - Late packets, duplicates, sequence and timestamp wrap, a large jump and a long silence.
  - RTCP and control messages pass through untouched.
- **Across codecs:** packetizer → impairment → jitter buffer → depacketizer for VP8, VP9, AV1, H264, H265 and Opus.
  Under reordering and jitter within the delay, every frame arrives intact. The same check fails without the jitter
  buffer.
- **End to end (python-integration):** `master` vs `master` with the jitter buffer, under clean, loss, reorder and
  jitter conditions. Measured: intact frames, latency (the added delay on a clean link has to equal the configured
  minimum), and the smoothness of the output frame rate.
