# PR 6: RTP/RTCP parsing

| | |
|---|---|
| Branch | `pr/06-rtp-parsing` |
| Base | `master` at `a782fe7d` |
| State | merged as [#1714](https://github.com/paullouisageneau/libdatachannel/pull/1714) (`194f2225`) |
| Requested | by the maintainer on 2026-12-10 ("RTP/RTCP parsing") |
| Risk | low: only rejects SDES packets whose chunks do not match their source count, and report blocks that do not fit |
| Size | +294 −27 in 4 files: library +18 −27, tests +276 |
| Owns | `src/rtp.cpp`, `test/rtcp_parsing.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slots) |
| Fixes | unit 1, plus the report block bounds found while testing the neighbours |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting. Attach graph 1 by dragging it into the
> description.

**Title:** Bound RTCP SDES chunks and report blocks to the packet

**Body:**

This fixes two RTCP parsing problems in `src/rtp.cpp`.

**SDES: one packet stalls the receive thread.** `RtcpSdes::isValid()` accepted any number of chunks, and
`getChunk(i)` walks all chunks before chunk `i`, so `isValid()` and `chunksCount()` were quadratic in the number of
chunks. `PeerConnection::dispatchMedia()` calls `chunksCount()` on each iteration of its loop, which made it cubic.
With two or more tracks, every incoming RTCP packet goes through that loop, so a single 4 KB SDES packet of 497
chunks, each with a 1-byte CNAME, blocks the receive thread:

| One such packet while RTP flows | `master` | This PR |
|---|---|---|
| Longest time without RTP | 6.3 s | 0.017 s |
| CPU | 6.4 s | 0.16 s |

RFC 3550 (6.5) says the source count of the header is the number of chunks, so `isValid()` now requires them to
match. That bounds a valid packet to 31 chunks, and `chunksCount()` simply returns the count. Browsers send one chunk
per SDES packet, with a matching count.

**SR/RR: report blocks past the end of the packet.** `RtcpSr::getReportBlock()` and `RtcpRr::getReportBlock()`
computed how many blocks fit with an offset 4 bytes too small: 24 instead of 28 for SR, 4 instead of 8 for RR. A
report 4 bytes short of a block returned a block that ended 4 bytes after the packet, which `dispatchMedia()` then
read. They now use `offsetof` of the report blocks, and return `nullptr` when the packet is shorter than that.

**Tests:** `test/rtcp_parsing.cpp` has four tests, all failing on `master`:

| Test | `master` | This PR |
|---|---|---|
| RTCP SDES chunk count: 0, 1, 2 and 31 chunks, items of several lengths, counts that do not match | fail | pass |
| RTCP SDES oversized packet: 8000 chunks in 64 KB, within 100 ms | fail (still parsing after 100 ms) | pass (0.1 ms) |
| RTCP report block bounds: SR and RR of exact, short and too short lengths | fail | pass |
| RTCP SDES with media flowing: two tracks, the 4 KB packet while RTP flows for 3 s | fail (0 RTP packets) | pass (294) |

AI disclosure: _to be filled in by the contributor_

## 2. Deep dive

### SDES before

```cpp
const RtcpSdesChunk *RtcpSdes::getChunk(int num) const {
	auto base = &_chunks;
	while (num-- > 0) {
		auto chunkSize = base->getSize(); // walks the items, fills a vector
		base = ... + chunkSize;
	}
	return base;
}

bool RtcpSdes::isValid() const {          // getChunk(0), getChunk(1), ... : quadratic
unsigned int RtcpSdes::chunksCount() const { // isValid(), then getChunk(i++) again: quadratic
```

And in `PeerConnection::dispatchMedia()`, for each RTCP packet when the connection has more than one track:

```cpp
for (unsigned int i = 0; i < sdes->chunksCount(); i++) { // chunksCount() on every iteration
	auto chunk = sdes->getChunk(i);
	ssrcs.insert(chunk->ssrc());
}
```

With n chunks that is about n³ calls to `RtcpSdesChunk::getSize()`: each iteration runs `isValid()` and the count walk, about n² / 2 each. A chunk with a 1-byte CNAME is 8 bytes, as
small as an empty one, but `getSize()` has to walk and store its item, so 497 such chunks in one 4 KB datagram cost
about 120 million `getSize()` calls. A 64 KB packet of 8000 chunks never finishes in practice.

The header has a 5-bit source count, which RFC 3550 defines as the number of chunks, but nothing checked it.

### SDES after

```cpp
while (size < chunksSize) {
	if (i == header.reportCount())
		return false; // more chunks than the source count
	...
}
return size == chunksSize && i == header.reportCount();
```

Checking the count inside the loop stops the walk at chunk 32, so `isValid()` is at most 32 × 31 / 2 `getSize()` calls
whatever the packet holds, and `dispatchMedia()` at most 31 iterations. `chunksCount()` returns the validated count.
`peerconnection.cpp` needs no change.

### Report blocks

| | Blocks start at | `master` subtracted | Effect |
|---|---|---|---|
| SR | 28: header 4, SSRC 4, NTP 8, RTP timestamp 4, packet count 4, octet count 4 | 24 | a packet of 48 bytes, 4 short of one block, returned block 0 |
| RR | 8: header 4, SSRC 4 | 4 | a packet of 28 bytes returned block 0 |

The returned block ends 4 bytes after the packet. `dispatchMedia()` reads its SSRC from the first 4 bytes, so with the
short packet last in a datagram it reads 4 bytes past the RTCP packet. And an SR shorter than 24 bytes made the
`size_t` subtraction wrap. Both functions now compute the bound from `offsetof(..., _reportBlocks)`, check that the
packet is at least that long, and the non-const overload calls the const one.

### ABI

No change: same functions, same signatures.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/rtcp_parsing.cpp`](../test/rtcp_parsing.cpp) | the four tests of this PR |
| `test/main.cpp` | 4 registrations after `RTCP APP integration` |
| `CMakeLists.txt` | `test/rtcp_parsing.cpp` added to the media tests |

### Unit tests

- **`test_rtcp_sdes_chunk_count()`:** SDES packets of 0, 1, 2 and 31 chunks, each with items of 0, 1, 2, 3 and 17
  bytes of text, so every padding case occurs: valid, counted right, and each chunk has its SSRC. Packets with one
  chunk more or fewer than their source count are invalid and count 0 chunks.
- **`test_rtcp_sdes_oversized()`:** 8000 chunks in 64 KB with a source count of 31, parsed in a detached thread: it
  must be rejected within 100 ms, so a slow parser fails the test instead of hanging it. This PR takes about 0.1 ms.
- **`test_rtcp_report_block_bounds()`:** SR and RR without blocks, 4 bytes short of one block, with one and with two
  blocks, and an SR shorter than its sender info. Every returned block must lie inside the packet.
- **`test_rtcp_sdes_media()`:** two connected peer connections, the sender with two send-only video tracks. RTP flows
  every 10 ms; then one SDES packet of 497 chunks, the most that fit in a 4 KB datagram, with the first chunk on the
  first track's SSRC. At least 100 RTP packets must arrive in the next 3 s.

### Mutation testing

Each part of the fix was undone on its own, then the unit suite and the end-to-end matrix were run against the mutant.

| Mutant | What it undoes | Unit tests | End to end |
|---|---|---|---|
| M1 | no source-count check | **fail**: chunk count, oversized | partly: with the count left unchecked, `chunksCount()` still returns at most 31, so a packet stops RTP for 0.2 s and one a second costs 2.1 s of CPU instead of 0.19 |
| M2 | the count is only checked after the walk, so all chunks are still walked | **fail**: oversized (613 ms) | not visible: a 4 KB packet is walked in about 1 ms; the 64 KB unit test catches it |
| M3 | SR offset back to 24 | **fail**: report block bounds | not visible: the 4 bytes read after a short report still lie in the receive buffer, so no crash; the unit test catches it |
| M4 | RR offset back to 4 | **fail**: report block bounds | not visible, as M3 |

### End to end

Harness in [`06-rtp-parsing/e2e/`](06-rtp-parsing/e2e/):

- **API:** two peer connections through the C API from Python ctypes, on loopback. The sender has two send-only video
  tracks, so the receiver parses every incoming RTCP packet to find its tracks.
- **Processes:** every run in its own process, 4 at a time.
- **Builds:** `master`, this PR and the mutants M1 to M4.
- **Scenarios:**

| Scenario | What happens |
|---|---|
| `sdes_once` | RTP every 10 ms; after 1 s one SDES packet of 497 chunks with a 1-byte CNAME each (3980 bytes): longest time without RTP, CPU |
| `sdes_repeated` | the same packet every second for 9 s: share of RTP delivered |
| `short_reports` | SR and RR 4 bytes shorter than their report count says, 100 a second for 5 s: RTP delivered, crashes |
| `valid_rtcp`, `rtp` | regression: a compound SR + SDES with one chunk every 100 ms, forwarded to the track; 20000 RTP packets; run 10 times with `master` and this PR alternating |

![One oversized SDES packet](06-rtp-parsing/1-sdes-once.png)

![One every second](06-rtp-parsing/2-sdes-repeated.png)

![Short reports](06-rtp-parsing/3-short-reports.png)

![Regression](06-rtp-parsing/4-regression.png)

![Live timeline](06-rtp-parsing/5-live-timeline.png)

![Live side by side: master left, this PR right](06-rtp-parsing/6-live.png)

In short:

| | `master` | This PR |
|---|---|---|
| One oversized SDES packet: longest time without RTP | 6.3 s | 0.017 s |
| One oversized SDES packet: CPU in the 8 s run | 6.4 s | 0.16 s |
| One every second for 9 s: RTP delivered | 11% | 100% |
| Short SR and RR, 100 a second: RTP delivered, crashes | 100%, none | 100%, none |
| Regression: valid SR + SDES compounds forwarded | 50 of 50 | 50 of 50 |
| Regression: 20000 RTP packets | 23,800 packets/s | 25,200 packets/s (faster in 5 of 10 rounds) |

The short reports do not crash `master`: the 4 bytes it reads after the packet still lie in the receive buffer. The
unit test shows the out-of-bounds block directly. No run crashed or hung.

Live recording, `master` left and this PR right, one oversized SDES packet every second:
[`live/rtcp-master-vs-pr.mp4`](06-rtp-parsing/live/rtcp-master-vs-pr.mp4).

Raw data: [`stats.json`](06-rtp-parsing/stats.json), [`regression.json`](06-rtp-parsing/regression.json),
[`live/rtcp-master-vs-pr-ticks.json`](06-rtp-parsing/live/rtcp-master-vs-pr-ticks.json).

### Run

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/tests
```

End to end, with a release build of each version as `libdatachannel.so`:

```
python3 e2e/run.py <report_dir> 5 master=<master.so> pr=<pr.so>
python3 e2e/regress.py <report_dir> 10 <master.so> <pr.so>
python3 e2e/ui.py <report_dir>/live/rtcp-master-vs-pr.mp4 master=<master.so> pr=<pr.so>
python3 e2e/report.py <report_dir>
```
