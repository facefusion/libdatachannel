# PR 2: Receive queue (proposal)

| | |
|---|---|
| Branch | `pr/02-receive-queue` (not created yet) |
| Base | `master` at `976f5757` |
| State | proposal |
| Requested | by the maintainer on 2026-12-10 ("General") |
| Fixes | unit 4 |
| Risk | medium: changes when a blocked receiving thread is released |
| Owns | `src/impl/datachannel.cpp`, `src/impl/websocket.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slot) |

## Problem

**Unit 4:** the receive queue blocks the pushing thread once it holds 1024 messages, and `close()` never stops the
queue.

- **Where:** `DataChannel::incoming()` (`src/impl/datachannel.cpp:236`) and `WebSocket::incoming()`
  (`src/impl/websocket.cpp:200`) call `mRecvQueue.push()`. With `RECV_QUEUE_LIMIT` = 1024
  (`src/impl/internals.hpp:46`), `Queue::push()` waits until the application reads a message or the queue is stopped.
- **The bug:** `DataChannel::close()` and `WebSocket::close()` never call `mRecvQueue.stop()`. When the application
  stops reading and closes the channel, the pushing thread waits forever.
- **Who is blocked:**
  - DataChannel: the SCTP receive thread of the peer connection, so every other channel of that connection stalls
    too, and the closed channel is never destroyed.
  - WebSocket: the shared poll thread, which serves every WebSocket of the process. This variant comes from reading
    the code and has not been run.
- **Trigger:** the peer sends more than 1024 messages to a channel the application doesn't read, then the channel is
  closed.
- **Evidence:** reproducer `DataChannel.incoming_queueFullThenClose` on `qa/revamp-test-suite`
  (`test/unit/impl/datachannel.cpp`, disabled with `#if 0` because it hangs).

`Track` is not affected: `Track::incoming()` drops packets when its queue is full (`src/impl/track.cpp:156`), which
is fine for media but not for a reliable DataChannel.

## Proposed fix

Stop the receive queue when the channel closes:

- `DataChannel::close()`: call `mRecvQueue.stop()` inside the `if (!mIsClosed.exchange(true))` block.
- `WebSocket`: call `mRecvQueue.stop()` when the socket reaches `Closed` (in `remoteClose()` or where the state
  changes to `Closed`).

`Queue::stop()` already wakes a waiting `push()`, which then returns without queuing. Messages queued before the
close stay readable: `Queue::pop()` keeps working after `stop()`.

The blocking itself stays. It is the backpressure of a reliable channel: dropping messages would break the
reliability guarantee. Only the "never released" part is a bug.

About 4 lines in the library.

## Tests

Through the public API, with the upstream test runner, in a new `test/receivequeue.cpp`:

- **DataChannel:** two local peer connections with two channels. The sender fills channel A beyond 1024 messages
  while the receiver doesn't read it, then the receiver closes A. Channel B must still deliver messages afterwards
  (the SCTP thread is free again), and A must be destroyed (checked with a `weak_ptr`).
- **WebSocket:** a local `WebSocketServer` and client, same pattern: an unread socket closed while full must not block
  a second WebSocket.
- **Neighbours:** messages queued before the close stay readable; a `Track` with a full queue keeps dropping and
  doesn't block (current behaviour, pinned down).

Without the fix, the DataChannel and WebSocket tests time out; the test has to fail rather than hang, so it runs the
blocking part on a thread with a deadline.

## Open question for the maintainer

Should a full queue keep blocking the receive thread at all? One unread channel stalls every channel of its peer
connection. An alternative is SCTP-level flow control per stream, which is a much larger change. This PR keeps the
current backpressure and only fixes the release on close.
