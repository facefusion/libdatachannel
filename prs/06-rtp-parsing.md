# PR 6: RTP/RTCP parsing (proposal)

| | |
|---|---|
| Branch | `pr/06-rtp-parsing` (not created yet) |
| Base | `master` at `976f5757` |
| State | proposal |
| Requested | by the maintainer on 2026-12-10 ("RTP/RTCP parsing") |
| Fixes | unit 1 |
| Risk | low: only rejects SDES packets that are invalid today |
| Owns | `src/rtp.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slot) |

## Problem

**Unit 1:** `RtcpSdes::getChunk(i)` walks all earlier chunks.

- **Where:** `src/rtp.cpp:534-588`, called from `PeerConnection::dispatchMedia()` (`src/impl/peerconnection.cpp:612`).
- **The bug:** `getChunk(i)` starts from the first chunk every time, so `isValid()` and `chunksCount()`, which call it
  for each chunk, are quadratic. `dispatchMedia()` calls `chunksCount()` in its loop condition and `getChunk(i)` in the
  loop body, which makes the whole loop cubic in the number of chunks.
- **Trigger:** one RTCP SDES packet of about 64 KB holding 8000 empty chunks, sent to a peer connection with more than
  one track.
- **Impact:** the receive thread stalls for hours: `isValid()` takes 14 s and one `chunksCount()` 28 s in a debug
  build. A remote denial of service with a single packet.
- **Evidence:** reproducer `RtcpSdes.chunksCount_maxSizedPacketIsFast` on `qa/revamp-test-suite`.

## Proposed fix

Within `src/rtp.cpp` only:

1. **Follow the spec:** RFC 3550 limits an SDES packet to the number of chunks in its 5-bit source count, at most 31.
   `isValid()` checks that the chunks found match `header.reportCount()`, and rejects the packet otherwise. With at
   most 31 chunks, even the cubic loop in `dispatchMedia()` is trivial, so `peerconnection.cpp` needs no change.
2. **Linear walks:** `isValid()` and `chunksCount()` advance a pointer from chunk to chunk instead of calling
   `getChunk(i)`, so their cost is linear whatever the count.

`chunksCount()` can then simply return the validated `reportCount()`.

## Tests

With the upstream test runner, in a new `test/rtcp_parsing.cpp`:

- **The DoS:** the 64 KB, 8000-chunk packet is rejected by `isValid()` in well under a millisecond. Without the fix:
  seconds in Release, run with a deadline so it fails rather than hangs.
- **Spec:** SDES packets with 0, 1 and 31 chunks are valid; a packet with more chunks than its source count, or fewer,
  is rejected; chunks with several items and padding are counted correctly.
- **End to end:** the same packet sent to a connected peer connection with two tracks; media keeps flowing.
- **Neighbours:** the other RTCP types that walk variable-length blocks with the same pattern (receiver reports with
  several report blocks, compound packets) are checked for linear cost and correct counts, so a similar bug elsewhere
  in `rtp.cpp` would show up.
