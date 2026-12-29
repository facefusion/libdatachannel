# PR 5: DTLS

| | |
|---|---|
| Branch | `pr/05-dtls` |
| Base | `master` at `a782fe7d` |
| State | merged as [#1713](https://github.com/paullouisageneau/libdatachannel/pull/1713) (`85bd5afd`) |
| Requested | by the maintainer on 2026-12-10 ("DTLS") |
| Risk | low: only changes how the retransmission timer schedules receives; when to retransmit is still decided by the TLS library |
| Size | +347 −15 in 5 files: library +20 −15, tests +327 |
| Owns | `src/impl/dtlstransport.cpp`, `src/impl/dtlstransport.hpp`, `test/dtls_loss.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slots) |
| Fixes | integration 8 |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting. Attach graph 1 by dragging it into the
> description.

**Title:** Fix DTLS retransmission timer scheduling

**Body:**

This fixes two problems with the DTLS handshake retransmission timer.

**GnuTLS: busy loop while waiting for the peer.** `gnutls_dtls_get_timeout()` returns 0 while no flight awaits
retransmission, as when the server waits for the client's first flight. `doRecv()` then scheduled itself again
immediately, so each waiting transport kept a thread pool thread at 100% until the flight arrived. A 10 ms minimum
fixes it:

| | `master` | This PR |
|---|---|---|
| CPU while both transports wait 2 s for the peer's first flight | 4.2 s | 0.017 s |

**All backends: timers bypass the receive counter.** `DtlsTransport::enqueueRecv()` coalesces receive tasks with `mPendingRecvCount`, and `doRecv()` decrements it. The
handshake retransmission timer calls `doRecv()` directly without incrementing it, so after the first timer fires the
counter is negative for the rest of the connection. While it is negative, `enqueueRecv()` queues one thread pool task
per incoming record instead of one at a time, and they all wait on `mRecvMutex`. Every `doRecv()` during the
handshake also arms another timer, and each of those re-arms itself until the handshake ends, so with packet loss
the timers pile up.

Measured with counters added to a build for this purpose only (two peers, the handshake with 40% loss, then 20000
messages; median of 3 runs):

| | `master` | This PR |
|---|---|---|
| Lowest value of the receive counter | −42 | 0 |
| Most receive tasks queued at once | 23 | 2 (one per transport) |
| Retransmission timers that ran a receive | 49 | 6 |

The timer is now scheduled through `enqueueRecv()`, so it is counted like any other receive, and stores a generation
number so only the most recently armed timer fires. The same change applies to the GnuTLS, Mbed TLS and OpenSSL
backends. When to retransmit is still decided by the TLS library: the retransmission times and the failure after
about 31 s against a silent peer are unchanged, and with OpenSSL, handshakes under random loss took exactly as long
as on `master` for all 20 seeds tried.

**Tests:** `test/dtls_loss.cpp` connects two peer connections through a UDP relay in the test. Two tests drop every
other DTLS packet until 4 per direction are lost and check that the handshake recovers, for a DataChannel (DTLS) and
for a video track (DTLS-SRTP). The third holds every DTLS packet back for 2 s and checks the process CPU in that time.
The relay uses POSIX sockets, so the tests do not run on Windows.

| Test | `master` OpenSSL | `master` GnuTLS | This PR, both |
|---|---|---|---|
| DTLS handshake under packet loss | pass | pass | pass |
| DTLS handshake while waiting for the peer | pass | **fail** (4.2 s CPU in 2 s) | pass |
| DTLS-SRTP handshake under packet loss | pass | pass | pass |

The receive counter is internal, so no test can fail on it without a hook. Would you accept a debug-only accessor so
a test can assert it directly?

Tested with OpenSSL and GnuTLS; the Mbed TLS change is the same one-line replacement, compiled by CI.

AI disclosure: _to be filled in by the contributor_

## 2. Deep dive

### Before

```cpp
void DtlsTransport::enqueueRecv() {
	if (mPendingRecvCount > 0)
		return;
	++mPendingRecvCount;
	ThreadPool::Instance().enqueue([weak_this = weak_from_this()]() { ... locked->doRecv(); });
}

void DtlsTransport::doRecv() {
	std::lock_guard lock(mRecvMutex);
	--mPendingRecvCount;
	...
	// OpenSSL: when the queue is empty while connecting
	handleTimeout(); // schedules doRecv() after the retransmission timeout
}
```

The timer's `doRecv()` decrements a counter nothing incremented. Each firing lowers it by one, for good:

- **No loss:** the 2–4 timers armed during the handshake fire about 1 s later, on the connected transport. The
  counter stays at −2.
- **With loss:** every incoming record during the handshake runs a `doRecv()`, which arms a timer; every timer runs
  a `doRecv()`, which arms the next one. Each chain re-arms until the handshake ends. With 40% loss the counter
  reached −36 to −45.

With the counter at −k, `enqueueRecv()` lets k+1 tasks be queued for one transport. They are serialized by
`mRecvMutex`, so nothing is processed twice or out of order, but each of them occupies a thread pool thread while it
waits for the mutex. That is thread pool load shared with every other connection in the process.

None of this changes when DTLS retransmits: OpenSSL, GnuTLS and Mbed TLS only resend when their own timer has
expired, so the surplus timers find nothing to do and re-arm.

### After

```cpp
void DtlsTransport::scheduleRecv(std::chrono::steady_clock::time_point time) {
	// The timer goes through enqueueRecv(), so the receive it triggers is counted like any other,
	// and only the most recently scheduled timer fires: each one replaces the previous ones.
	unsigned int generation = ++mRecvTimerGeneration;
	ThreadPool::Instance().schedule(time, [weak_this = weak_from_this(), generation]() {
		if (auto locked = weak_this.lock())
			if (locked->mRecvTimerGeneration == generation)
				locked->enqueueRecv();
	});
}
```

The three backends call `scheduleRecv()` where they scheduled `doRecv()` before.

- **Counted:** the timer's receive goes through `enqueueRecv()`. If a receive is already queued, the timer adds
  nothing: the queued `doRecv()` handles the timeout itself once the incoming queue is empty, after the timer's
  deadline, because it runs later.
- **One timer:** each `doRecv()` during the handshake still re-arms with the TLS library's current timeout, which is
  the right deadline; older timers see a newer generation and return.

Calling `enqueueRecv()` from the timer instead of incrementing the counter when arming it matters: incrementing at
arming time would make `enqueueRecv()` skip incoming records until the timer fires, up to a second later.

### GnuTLS: the zero timeout

```cpp
ret = gnutls_handshake(mSession);
if (ret == GNUTLS_E_AGAIN) {
	auto timeout = milliseconds(gnutls_dtls_get_timeout(mSession)); // 0 while waiting for the peer
	// schedule doRecv() after timeout
```

`gnutls_dtls_get_timeout()` returns the time left until the current flight must be retransmitted. While the server
waits for the client's first flight it has sent nothing, so it returns 0, and the timer reschedules `doRecv()`
immediately, tens of thousands of times a second. It stops when the first flight arrives. On loopback that is
within milliseconds, but if that flight is lost, or the peer is slow, the transport keeps a core busy for a second or
more; against a peer that never sends it, until the handshake fails after 30 s.

The PR waits at least 10 ms. A real retransmission timeout is never under 10 ms (GnuTLS starts at 1 s), so this only
changes the zero case. Mbed TLS falls back to `MBEDTLS_SSL_DTLS_TIMEOUT_DFL_MIN` when no timer is set, and OpenSSL
schedules nothing when `DTLSv1_get_timeout()` reports no timer, so neither has this problem.

### ABI

No change: `dtlstransport.hpp` is an internal header.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/dtls_loss.cpp`](../test/dtls_loss.cpp) | the three tests of this PR, with the lossy relay |
| `test/main.cpp` | 3 registrations after `WebRTC remote candidate after close`, not on Windows |
| `CMakeLists.txt` | `test/dtls_loss.cpp` added to `TESTS_SOURCES` |

### Unit tests

- **Relay:** two UDP sockets on the loopback interface. Each peer connection learns only the relay's port as the
  other's candidate (descriptions are passed without candidates, and only loopback UDP candidates are forwarded,
  rewritten to the relay). DTLS packets are recognized by their first byte (20 to 63, RFC 7983); every other one is
  dropped in each direction until 4 have been dropped.
- **`test_dtls_handshake_loss()`:** a DataChannel must open and deliver a message within 30 s, and the relay must
  have dropped packets, so the test cannot pass without retransmissions.
- **`test_dtls_handshake_idle()`:** the relay holds back every DTLS packet. Once it has held one back, the test
  measures the process CPU for 2 s, then releases the packets and waits for a message. It fails above 0.5 s of CPU:
  `master` with GnuTLS uses 4.2 s, this PR 0.017 s, OpenSSL 0.004 s.
- **`test_dtls_srtp_handshake_loss()`:** the same with a send-only VP8 track, so the DTLS-SRTP transport, which
  derives from `DtlsTransport`, goes through the same recovery.

### Mutation testing

Each part of the fix was undone on its own, then the unit suite and the end-to-end matrix were run against the
mutant. The instrumented measurement is the median of 3 runs with 40% handshake loss.

| Mutant | What it undoes | Unit tests | Caught by |
|---|---|---|---|
| M1 | the timer calls `doRecv()` again, generation kept | pass | instrumented: counter −4, 5 tasks queued at once (PR: 0 and 2) |
| M2 | no generation: every armed timer fires | pass | instrumented: 19 timers ran a receive (PR: 6) |
| M3 | no 10 ms minimum (GnuTLS) | **fail**: `DTLS handshake while waiting for the peer`, 4.3 s CPU in 2 s | e2e: 68 s CPU against a silent peer (PR: 0.3 s) |

M1 and M2 cannot be caught by a unit test, because the counter and the timers are internal: that is the question to
the maintainer in the PR message. M3 is caught by the unit test and by the end-to-end run.

### End to end

Harness in [`05-dtls/e2e/`](05-dtls/e2e/):

- **API:** two peer connections through the C API from Python ctypes, reaching each other only through a UDP relay
  in the same process, built like the one in the unit tests.
- **Processes:** every run in its own process.
- **Builds:** `master`, this PR and the mutants M1 and M2 with OpenSSL; `master`, this PR and the mutant M3 with GnuTLS.
- **Scenarios:**

| Scenario | What happens |
|---|---|
| `lossy_handshake` | every other DTLS packet dropped, 4 per direction: time until the DataChannel opens, timer re-arms (OpenSSL verbose log) |
| `random_handshake` | each DTLS packet dropped with 30% probability, one random stream per direction, seeds 1 to 20 |
| `silent_peer` | every DTLS packet of the answerer dropped: retransmission times, failure time, process CPU |
| `flood_after_loss` | the lossy handshake, 2.5 s for the timers to fire, then 20000 messages of 1 KiB |
| `connect`, `messages` | regression: the same without loss, run 10 times with `master` and this PR alternating |

![Receive counter, instrumented builds](05-dtls/1-receive-counter.png)

![GnuTLS CPU during the handshake](05-dtls/2-gnutls-cpu.png)

![Timer re-arms during a lossy handshake](05-dtls/3-timer-arms.png)

![Handshake under loss and retransmission schedule](05-dtls/4-retransmissions.png)

![Regression](05-dtls/5-regression.png)

![Live timeline, OpenSSL](05-dtls/6-live-timeline.png)

![Live side by side, GnuTLS: master left, this PR right](05-dtls/7-live-gnutls.png)

![Live side by side, OpenSSL: master left, this PR right](05-dtls/8-live-openssl.png)

In short:

| | `master` | This PR |
|---|---|---|
| GnuTLS, CPU during a lossy handshake | 2.44 s | 0.04 s |
| GnuTLS, CPU against a silent peer until failure (30 s) | 68 s | 0.3 s |
| OpenSSL, timer re-arms during a lossy handshake | 16 | 11 |
| Lossy handshake, time to open (OpenSSL / GnuTLS) | 4.21 s / 3.06 s | 4.21 s / 3.02 s |
| Silent peer: retransmissions at, failure at | 1, 3, 7, 15 s; 31 s | the same |
| Random 30% loss, 20 seeds, OpenSSL | 15 opened, median 4.21 s | identical on every seed |
| Random 30% loss, 20 seeds, GnuTLS | 18 opened, median 8.1 s | 19 opened, median 9.0 s; 5 seeds differ, 3 faster, 2 slower |
| Regression: connect, no loss | 0.019 s | 0.019 s |
| Regression: messages, 30 alternating rounds | 247.1 Mbit/s | 246.1 Mbit/s (faster in 13 of 30) |

With GnuTLS, the removed busy loop changes when the handshake reads, so under random loss a few seeds lose different
packets; the outcomes go both ways. No run crashed or hung.

Live recordings, `master` left and this PR right, five lossy handshakes one after the other, with the timer re-arms
and the process CPU: [GnuTLS](05-dtls/live/dtls-gnutls-master-vs-pr.mp4), [OpenSSL](05-dtls/live/dtls-master-vs-pr.mp4).

Raw data: [`instrumented.json`](05-dtls/instrumented.json), [`stats.json`](05-dtls/stats.json),
[`regression.json`](05-dtls/regression.json), [`random-loss.txt`](05-dtls/random-loss.txt), and the ticks of each
recording in [`live/`](05-dtls/live/).

### GnuTLS note

With GnuTLS, `WebSocketServer TLS concurrent send and receive` failed in 1 of 2 runs on `master` and in 1 of 2 runs
with this PR ("Send failed"). That is TLS over TCP, not DTLS, and it is flaky on `master` already; not part of this
PR.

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
python3 e2e/ui.py <report_dir>/live/clip.mp4 master=<master.so> pr=<pr.so>
SEED=<n> python3 e2e/scenario.py <so> random_handshake
python3 e2e/report.py <report_dir>
```

The instrumented measurement needs counters compiled into `dtlstransport.cpp`; the patch used is in
[`e2e/instrument.py`](05-dtls/e2e/instrument.py), with the probe program [`e2e/probe.cpp`](05-dtls/e2e/probe.cpp).
