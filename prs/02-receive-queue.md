# PR 2: Receive queue

| | |
|---|---|
| Branch | `pr/02-receive-queue` |
| Base | `master` at `a782fe7d` |
| State | merged as [#1710](https://github.com/paullouisageneau/libdatachannel/pull/1710) (`80c3f2c7`) |
| Changed in review | the DataChannel part was dropped, as [#1709](https://github.com/paullouisageneau/libdatachannel/pull/1709) already fixed it; the WebSocket queue stops in `remoteClose()` instead of `close()`, so messages received until the peer has answered the close are kept; the queue starts again in `open()`, so a WebSocket still receives after being closed and reopened. The rest of this file describes the version before the review |
| Requested | by the maintainer on 2026-12-10 ("General") |
| Risk | low: only changes what happens when a channel is closed while its receive queue is full |
| Size | +274 −0 in 5 files: library +11, tests +263 |
| Owns | `src/impl/queue.hpp`, `src/impl/websocket.cpp`, `test/receivequeue.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slots) |
| Fixes | unit 4 |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting. Attach graph 1 and
> `live/dc_close_full-master-vs-pr.mp4` by dragging them into the description.

**Title:** Release a full receive queue on close

**Body:**

When the application does not read a DataChannel or a WebSocket, its receive queue fills up, and the thread
delivering messages waits in `incoming()` for room. That is the intended backpressure. But `close()` never stops the
queue, so the thread keeps waiting after the channel is closed, for good:

- DataChannel: the SCTP receive thread of the peer connection. Every other channel of that connection stalls, and
  `rtcDeletePeerConnection()` hangs.
- WebSocket: the shared poll thread. Every other WebSocket of the process stalls.

This PR stops the receive queue when the channel is closed. `Queue::stop()` wakes the waiting `push()`, which returns
without queuing. Messages queued before the close stay readable, and the backpressure while the channel is open is
unchanged. One side effect: a WebSocket no longer queues messages that arrive after `close()`, during the close
handshake, the same as a closed DataChannel.

**Tests:** `test/receivequeue.cpp` fills one channel beyond the queue limit without reading it, closes it, and checks
that a second channel served by the same thread still receives messages, for DataChannel and WebSocket. The tests
run the blocking calls with a deadline, so without the fix they fail instead of hanging.

| Test | `master` | This PR |
|---|---|---|
| DataChannel receive queue release on close | **fail**: other channel stalled | pass |
| WebSocket receive queue release on close | **fail**: other WebSocket stalled | pass |

End to end, through the C API with sender and receiver in separate processes (5 runs each):

| | `master` | This PR |
|---|---|---|
| Other DataChannels resume after `close()` | 0 of 5 (stalled for good) | 5 of 5, after 0.3 ms |
| Other WebSocket resumes after `close()` | 0 of 5 (stalled for good) | 5 of 5, after 0.8 ms |
| Flood-and-close cycles on one peer connection | 0 of 20 | 20 of 20 |
| `rtcDeletePeerConnection()` afterwards | hangs | returns at once |

Throughput and latency of normal traffic are the same as `master`.

AI disclosure: _to be filled in by the contributor_

Open question: should a full queue keep blocking the receive thread at all? One unread channel still stalls every
channel of its peer connection while it is open. This PR keeps that backpressure and only fixes the release on close.

## 2. Deep dive

### Before

`DataChannel::incoming()` and `WebSocket::incoming()` push every message into `mRecvQueue`, a `Queue` limited to
`RECV_QUEUE_LIMIT` (1024) messages. `Queue::push()` waits until there is room or the queue is stopped:

```cpp
mPushCondition.wait(lock, [this]() { return mLimit == 0 || mQueue.size() < mLimit || mStopping; });
```

Room appears only when the application calls `receive()`. Nothing in `close()` stops the queue, so closing an unread
channel left the delivering thread waiting until the application read the closed channel, which it usually never
does.

`Track` is not affected: `Track::incoming()` drops packets when its queue is full, which is fine for media but not for
a reliable DataChannel.

### After

```cpp
// DataChannel::close(), inside if (!mIsClosed.exchange(true))
mRecvQueue.stop();

// WebSocket::close(), inside if (s == State::Connecting || s == State::Open)
mRecvQueue.stop();
```

Both stops run once, on the transition to closed. In `DataChannel::close()` the stop comes before `closeStream()`, so
nothing that runs during the close can wait on the stuck thread.

- **Queued messages:** `Queue::pop()` keeps working after `stop()`, so the 1024 messages queued before the close stay
  readable.
- **Messages after the close:** a `push()` after `stop()` returns without queuing.
  - DataChannel: no change, `incoming()` already ignores messages once the channel is closed.
  - WebSocket: `incoming()` does not check the state, so messages that arrive during the close handshake used to be
    queued after `close()`. Now they are dropped, like on a closed DataChannel. The application asked to close, so
    it does not expect more messages.
- **Backpressure:** unchanged while the channel is open.

### ABI

No change: only two `.cpp` files.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/receivequeue.cpp`](../test/receivequeue.cpp) | both tests of this PR |
| `test/main.cpp` | 2 test registrations: after `WebRTC reliability mode` and after `WebSocketServer` |
| `CMakeLists.txt` | `test/receivequeue.cpp` added to `TESTS_SOURCES` |

### Unit tests

`test_datachannel_receive_queue_close()`:

1. Two peer connections, with two negotiated channels: `full` and `other`. Both are served by the same SCTP thread.
2. `full` has no message callback and is never read. The sender sends 1100 messages on it.
3. Wait until 1024 messages are queued, then send a ping on `other`.
4. Close `full` on another thread, with a deadline of 5 s.
5. Checks: `close()` returns, the ping on `other` arrives within 5 s, and `full` still returns a queued message.
6. On failure, the test reads `full` empty, which releases the stuck thread, so the peer connections can close and
   the run continues.

`test_websocket_receive_queue_close()` does the same with a `WebSocketServer` and two clients: the first server-side
socket is never read, the second carries the ping. Both sockets are served by the shared poll thread.

### Mutation testing

Every library change was mutated on its own, with the full suite run each time:

| Mutant | Unit tests | End to end (DataChannel / WebSocket recovery) |
|---|---|---|
| `master`: both stops removed | 2 fail | 0/5 / 0/5 |
| M1: no stop in `DataChannel::close()` | DataChannel test fails | 0/5 / 5/5 |
| M2: no stop in `WebSocket::close()` | WebSocket test fails | 5/5 / 0/5 |
| M3: DataChannel stop moved after `triggerClosed()` | pass | 5/5 / 5/5 |
| this PR | pass | 5/5 / 5/5 |

- **M3 is equivalent:** the order inside the close block does not matter, because nothing there waits on the stuck
  thread. The stop stays first, so no future change to that block can deadlock on it.
- **A first version** stopped the WebSocket queue unconditionally at the top of `close()`. The mutant that only stops
  it on the Connecting/Open → Closing transition passed every test, because a socket stuck this way cannot already
  be closing: the close frame would have to be processed by the stuck thread. The PR uses that narrower placement.

### End to end

Harness in [`02-receive-queue/e2e/`](02-receive-queue/e2e/), run with the python-integration setup:

- **API:** the libdatachannel C API through ctypes, as an application loads it.
- **Processes:** the receiver and the sender run in separate processes and connect over the loopback interface. Each
  build runs against itself.
- **Builds:** `master` (`b26bea47`), this PR (`0b937312`) and the mutants M1–M3, built from the same tree.
- **Scenarios:**

| Scenario | What happens |
|---|---|
| `dc_close_full` | four channels carry pings at 50 Hz each; a fifth channel is flooded with 3000 messages, never read, and closed after 2 s |
| `ws_close_full` | the same with two WebSockets of one server |
| `dc_cycles` | 20 flood-and-close cycles with fresh channels on one peer connection, pings on four other channels |
| `dc_bulk`, `ws_bulk` | regression: 20000 messages of 1 KiB, read by callback |
| `dc_latency` | regression: 1000 pings at 100 Hz on an idle channel |

The matrix ran 5 times per build and scenario (150 runs, no errors). The regression scenarios ran again 10 times with
`master` and this PR alternating, so both see the same machine load.

![DataChannel timeline: master stays stalled after close(), this PR recovers](02-receive-queue/1-datachannel-timeline.png)

![WebSocket timeline](02-receive-queue/2-websocket-timeline.png)

![Recovery after close() per build and mutant](02-receive-queue/3-mutation-matrix.png)

![Flood-and-close cycles survived](02-receive-queue/4-cycles.png)

![Teardown](02-receive-queue/5-teardown.png)

![Throughput](02-receive-queue/6-throughput.png)

![Latency](02-receive-queue/7-latency.png)

![Live side by side: master left, this PR right](02-receive-queue/8-live-datachannel.png)

In short:

| | `master` | This PR |
|---|---|---|
| Other DataChannels after `close()` | stalled for the whole 5 s window, 0 of 5 runs recover | recover after 0.3 ms (median), 5 of 5 |
| Other WebSocket after `close()` | stalled, 0 of 5 | recovers after 0.8 ms, 5 of 5 |
| Longest gap on the other channels after `close()` | 5000 ms (the whole window) | 20 ms (the ping interval) |
| Flood-and-close cycles survived | 0 of 20 | 20 of 20 |
| `rtcDeletePeerConnection()` after the cycles | hangs (did not return within 10 s) | returns at once |
| Messages readable from the closed channel | 1024 | 1024 |
| While the queue is full and the channel open | other channels wait | other channels wait (backpressure unchanged) |
| Throughput, DataChannel / WebSocket (median of 10) | 443 / 973 Mbit/s | 445 / 897 Mbit/s |
| Latency p50 / p95, idle DataChannel (median of 10) | 0.234 / 0.362 ms | 0.244 / 0.363 ms |

The throughput runs vary a lot between rounds (WebSocket: 508–1075 Mbit/s on both builds). Paired by round, this PR
was faster in 6 of 10 DataChannel rounds and 5 of 10 WebSocket rounds, so the difference is noise. The code paths
measured there do not change.

On `master`, other traffic only resumes when the application keeps reading the channel it has closed, which
releases the stuck thread.

Live recordings, `master` left and this PR right, same scenario at the same time:
[`live/dc_close_full-master-vs-pr.mp4`](02-receive-queue/live/dc_close_full-master-vs-pr.mp4) and
[`live/ws_close_full-master-vs-pr.mp4`](02-receive-queue/live/ws_close_full-master-vs-pr.mp4).

Raw data: [`stats.csv`](02-receive-queue/stats.csv), [`stats.json`](02-receive-queue/stats.json),
[`regression.json`](02-receive-queue/regression.json), [`timelines.json`](02-receive-queue/timelines.json).

### Unrelated observation

In 1 of 90 bulk runs, on `master`, 8 of 20000 messages on a reliable DataChannel did not arrive within 60 s. The
harness does not check the return value of `rtcSendMessage()`, so the sender may have dropped them. It did not happen
with this PR, but the code path is the same in both builds. Not part of this PR; worth a closer look later.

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
python3 e2e/report.py <report_dir>
python3 e2e/ui.py dc_close_full <clip.mp4> master=<master.so> pr=<pr.so>
```
