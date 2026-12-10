# PR 5: DTLS (proposal)

| | |
|---|---|
| Branch | `pr/05-dtls` (not created yet) |
| Base | `master` at `976f5757` |
| State | proposal |
| Requested | by the maintainer on 2026-12-10 ("DTLS") |
| Fixes | integration 8 |
| Risk | medium: changes how receive and retransmission tasks are scheduled during the handshake |
| Owns | `src/impl/dtlstransport.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slot) |

## Problem

**Integration 8:** the DTLS transport loses track of its scheduled receives.

- **Where:** `DtlsTransport::enqueueRecv()` (`src/impl/dtlstransport.cpp:32-42`) counts pending `doRecv()` tasks in
  `mPendingRecvCount` and enqueues no new one while one is pending. `doRecv()` always decrements the counter.
- **The bug:** the handshake retransmission timer also schedules `doRecv()`, without incrementing the counter. After
  the first timer, the counter is negative for the rest of the connection.
- **Effect:**
  - coalescing never happens again: every incoming DTLS record queues its own thread pool task;
  - during the handshake, each of those `doRecv()` calls arms another retransmission timer, so timer chains pile up
    with every handshake packet received. The verbose log of a lossy handshake shows 8 timers re-armed within the same
    millisecond.
- **Not affected:** correctness. DTLS still retransmits as specified (1, 2, 4, 8, 16 s, then failure after about
  31 s), because the TLS libraries only resend when their own timer expired. The cost is CPU and thread pool load.
- **Evidence:** python-integration handshakes under loss, verbose log.

The report named the OpenSSL backend. Reading `master` shows the same pattern in all three backends:

| Backend | Timer that calls `doRecv()` without incrementing |
|---|---|
| GnuTLS | `src/impl/dtlstransport.cpp:213` |
| Mbed TLS | `src/impl/dtlstransport.cpp:553` |
| OpenSSL | `src/impl/dtlstransport.cpp:1056` (in `handleTimeout()`) |

## Proposed fix

Keep timers out of the counter, and keep a single timer armed:

- The timer callback calls a separate entry point that runs the receive and timeout handling without decrementing
  `mPendingRecvCount`, so the counter only ever counts tasks from `enqueueRecv()`.
- A generation number (or the deadline) of the armed timer is stored; arming a new timer replaces it, and a firing
  timer whose generation is outdated returns immediately. At most one timer chain exists per transport.

Incrementing the counter before scheduling the timer would also balance it, but then `enqueueRecv()` would skip new
records until the timer fires, delaying the handshake by up to a second. That is why the timer gets its own path.

## Tests

With the upstream test runner, in a new `test/dtls_timers.cpp`:

- **Counter:** two peer connections through a lossy local relay (handshake packets dropped so that retransmission
  timers fire). After the handshake, the number of pending receive tasks returns to 0, and the number of armed timers
  never exceeds 1. This needs a small test hook (a counter readable in debug builds) or measuring thread pool tasks
  per incoming record.
- **Timing:** against a silent peer, retransmissions still happen at 1, 2, 4, 8 and 16 s and the transport fails after
  about 31 s (pins down that the fix keeps RFC behaviour).
- **Backends:** CI builds GnuTLS, Mbed TLS and OpenSSL; the tests run against each.
- **Neighbours:** the same lossy-handshake test through `PeerConnection` with media, so DTLS-SRTP
  (`dtlssrtptransport.cpp`, which derives from `DtlsTransport`) is covered.

## Open question for the maintainer

Would you accept a debug-only counter of pending receive tasks and armed timers for the test, or should the test only
observe behaviour (handshake time and thread pool load under loss)?
