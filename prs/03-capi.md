# PR 3: C API

| | |
|---|---|
| Branch | `pr/03-capi` |
| Base | `master` at `a782fe7d` |
| State | merged as [#1711](https://github.com/paullouisageneau/libdatachannel/pull/1711) (`530762cb`) |
| Changed in review | the tests include `rtc.hpp` to link on Windows, and compile the RTP helpers only with media support. The rest of this file describes the version before the review |
| Requested | by the maintainer on 2026-12-10 ("C API") |
| Risk | medium: changes how C API objects are destroyed by `rtcCleanup()` and at process exit |
| Size | +355 −24 in 4 files: library +53 −24, tests +302 |
| Owns | `src/capi.cpp`, `test/capi_lifetime.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slots) |
| Fixes | integration 1, 2, 3 (also listed as unit 9, 10, 11), plus the replacement metadata bug found while testing |

## 1. PR message

> Draft. `CONTRIBUTING.md` requires the description to be in the contributor's own words and to disclose the use
> of AI tools: adjust it and fill in the disclosure before posting. Attach graph 1 and
> `live/capi-master-vs-pr.mp4` by dragging them into the description.

**Title:** Fix C API media interceptor, rtcCleanup() deadlock and exit order

**Body:**

This fixes three bugs in `capi.cpp` that hit every application using the C API, which includes most language
bindings.

1. **The media interceptor inverts its callback.** `MediaInterceptor::incoming()` builds the result vector but never
   hands it back. Packets the callback forwards are moved out and lost; packets it drops or replaces are delivered
   unchanged. With two or more tracks, `dispatchMedia()` dereferences the moved-out pointers and crashes on the first
   packet. A replacement from `rtcCreateOpaqueMessage()` also lacked the type and SSRC of the packet it replaced, so
   with several tracks it was not dispatched to any track.
2. **`rtcCleanup()` deadlocks when objects are still alive**, which `DOC.md` describes as supported. `eraseAll()`
   destroys the objects while holding the C API mutex; destroying a peer connection fires its state callback, whose
   wrapper locks the same mutex to look up the user pointer.
3. **Use-after-free at process exit with live objects.** The static maps are destroyed in reverse order of
   declaration, so `userPointerMap` and the mutex are gone before the remaining peer connections are destroyed and
   fire their callbacks.

The fixes:

1. `messages.swap(result)`, and the replacement gets the type, stream and DSCP of the message it replaces.
2. `eraseAll()` moves the objects out of the maps under the lock and destroys them after releasing it. The user
   pointers are cleared last, so the callbacks fired during destruction still get theirs.
3. The maps and the mutex are allocated once and never destroyed. Objects still alive at exit are no longer destroyed
   during static destruction; the operating system releases them with the process. `rtcCleanup()` still destroys
   them explicitly.

**Tests:** `test/capi_lifetime.cpp`, through the C API only:

| Test | `master` | This PR |
|---|---|---|
| C API media interceptor | **fail**: forwarded packets do not arrive | pass |
| C API media interceptor with two tracks | **crash** (SIGSEGV) | pass |
| C API cleanup with live callbacks | **fail**: `rtcCleanup()` deadlocked | pass |

The process exit cannot be tested inside the test runner; it is covered end to end below.

End to end, through the C API from Python, every run in its own process (5 runs each):

| | `master` | This PR |
|---|---|---|
| Interceptor, 1 track: packets as the callback returned them | 0 of 150 (100 wrong ones arrive) | 150 of 150 |
| Interceptor, 2 tracks | crashes, 5 of 5 runs | 300 of 300 |
| `rtcCleanup()` with live objects | deadlocked, 5 of 5 | returns in 5 ms |
| Exit with live objects | SIGSEGV, 5 of 5; ASan: heap-use-after-free | clean exit |

Connection setup and message throughput are unchanged.

AI disclosure: _to be filled in by the contributor_

Open question: is it acceptable that objects still alive at process exit are no longer destroyed? Destroying them
during static destruction is what crashes today, and the thread pool and other globals may already be gone at that
point. An application that wants them closed cleanly can call `rtcCleanup()` before exiting.

## 2. Deep dive

### Bug 1: the media interceptor

`rtcSetMediaInterceptorCallback()` installs a `MediaInterceptor` as the peer connection's media handler. For each
incoming message, the callback returns the original pointer (forward), null (drop) or a message from
`rtcCreateOpaqueMessage()` (replace).

On `master`, `incoming()` fills `result` but never writes it back:

- **Forwarded:** `result.push_back(std::move(msg))` leaves a null pointer in `messages`, which is what gets delivered.
- **Dropped and replaced:** the original stays in `messages` and is delivered unchanged. The replacement is lost with
  `result`.

So the callback's decision is exactly inverted. What happens to the null pointers depends on the track count:

- **One track:** `dispatchMedia()` passes them to `Track::incoming()`, which ignores null messages. Forwarded packets
  vanish silently.
- **Two or more:** `dispatchMedia()` reads `message->type` and `message->stream` to find the track: null dereference,
  SIGSEGV on the first packet.

With the swap in place, a second bug appeared: with two tracks, every replaced packet was lost. `Message` carries
`type`, `stream` (the SSRC for media) and `dscp` besides the bytes. `rtcCreateOpaqueMessage()` only has the bytes,
so the replacement had `stream = 0`, and `dispatchMedia()` found no track for SSRC 0. The interceptor now copies
those three fields from the message being replaced. With one track the SSRC is not used, which is why the
single-track test passes without it.

### Bug 2: `rtcCleanup()` deadlock

```
rtcCleanup → eraseAll (holds mutex) → ~PeerConnection → close → changeState(Closed)
           → state callback wrapper → getUserPointer → mutex.lock()   // same thread, non-recursive
```

`eraseAll()` now:

1. moves every map into a local with `std::exchange` while holding the lock, so no other thread can see a half-erased
   map;
2. releases the lock and clears the locals, which destroys the objects and fires their callbacks. The callbacks lock
   the mutex normally;
3. takes the lock again and clears `userPointerMap`.

Step 3 must come last: clearing the user pointers first (mutant M3) lets the deadlock go but hands every callback a
null user pointer, which the application cannot tell from "no pointer set".

### Bug 3: exit order

Namespace-scope objects are destroyed in reverse order of declaration. On `master`, `mutex` and `userPointerMap` are
declared last, so they are destroyed first; then `peerConnectionMap` destroys the remaining peer connections, whose
callbacks lock the destroyed mutex and read the freed map. Under ASan: `heap-use-after-free` in `getUserPointer()`.
Without ASan: SIGSEGV at exit, every run.

Each map and the mutex is now a reference to an object allocated with `new` and never deleted, the usual way to
avoid destruction order problems for globals. At exit nothing in the C API is destroyed. Objects the application
left alive are leaked like any other allocation, and the operating system closes their sockets. Before, those
destructors ran during static destruction, when other globals, such as the thread pool, may already be gone.

Changing the declaration order instead would only fix this one pair of objects, and the destructors would still run
during static destruction.

### ABI

No change: one `.cpp` file, no header.

## 3. Testing structure

### Files

| File | Purpose |
|---|---|
| [`test/capi_lifetime.cpp`](../test/capi_lifetime.cpp) | the three tests of this PR |
| `test/main.cpp` | 3 registrations, after `C API cleanup`, so they run last |
| `CMakeLists.txt` | `test/capi_lifetime.cpp` added to `TESTS_SOURCES` |

### Unit tests

`test_capi_media_interceptor(trackCount)`, run with 1 and 2 tracks:

1. Two C API peer connections, the sender with `trackCount` VP8 tracks, each with its own SSRC.
2. An interceptor on the receiver: by sequence number, `n % 4 == 1` is dropped, `n % 4 == 3` is replaced by a copy
   whose last byte is `0xEE`, and every other packet is forwarded.
3. 40 RTP packets per track. Checks per track and sequence number: forwarded packets arrive unchanged, dropped ones
   do not arrive, and replaced ones arrive with the replacement byte.

On `master` the two-track test crashes the runner, so it is registered after the one-track test, which already fails
cleanly.

`test_capi_cleanup_live_callbacks()`:

1. A peer connection with a state callback, a DataChannel with a closed callback and, with WebSocket support, a
   connected WebSocket with a closed callback, all with a user pointer.
2. `rtcCleanup()` on another thread, with a deadline of 20 s.
3. Checks: it returns, and the state callback received `RTC_CLOSED` with its user pointer.

It is registered last: if `rtcCleanup()` deadlocks, the C API mutex stays locked and every later C API test would
hang.

### Mutation testing

Every library change was mutated on its own, with the full suite and the end-to-end matrix run each time:

| Mutant | Unit tests | End to end |
|---|---|---|
| `master` | interceptor fails, two-track test crashes the runner, cleanup fails | every bug scenario fails |
| M1: no `messages.swap(result)` | interceptor fails, two-track test crashes the runner | interceptor: 0 correct with 1 track, SIGSEGV with 2 |
| M2: objects destroyed under the lock (the `master` `eraseAll()`) | cleanup fails: deadlock | `rtcCleanup()` never returns, 5 of 5 |
| M3: user pointers cleared before the objects are destroyed | cleanup fails: no user pointer in the state callback | `rtcCleanup()` returns, but no callback gets its user pointer |
| M4: static maps and mutex (the `master` declarations) | pass | exit: SIGSEGV 5 of 5; ASan: heap-use-after-free 5 of 5 |
| M5: no type, stream and DSCP copied to the replacement | two-track test fails: replaced packet missing | interceptor, 2 tracks: 200 of 300, the 100 replaced packets lost |
| this PR | pass | every scenario passes |

M4 can only be caught outside the test runner: it needs a process that exits with live objects. That is why the
exit check is part of the end-to-end run and not a unit test.

### End to end

Harness in [`03-capi/e2e/`](03-capi/e2e/):

- **API:** the C API through Python ctypes, as an application loads it.
- **Processes:** every run in its own process, so a crash or a deadlock is measured from the exit status and a
  deadline instead of taking the harness down.
- **Builds:** `master` (`b26bea47`), this PR (`0ded8037`), the mutants M1–M5, and ASan builds of `master`, this PR
  and M4, loaded with `LD_PRELOAD` of the sanitizer runtimes.
- **Scenarios:**

| Scenario | What happens |
|---|---|
| `interceptor_1` | 200 RTP packets on 1 track through an interceptor that forwards, drops and replaces |
| `interceptor_2` | the same on 2 tracks |
| `cleanup` | `rtcCleanup()` with a connected peer connection pair, a DataChannel, a track and a WebSocket pair, all with callbacks and user pointers |
| `exit` | the same objects alive, then a normal interpreter exit |
| `churn` | regression: 30 peer connection pairs created, connected and deleted |
| `messages` | regression: 20000 DataChannel messages of 1 KiB through the C API callbacks |

5 runs per build and scenario. The regression scenarios ran again 10 times with `master` and this PR alternating.

![Runs that behave correctly per build and mutant](03-capi/1-outcome-matrix.png)

![Media interceptor](03-capi/2-interceptor.png)

![rtcCleanup() with live objects](03-capi/3-cleanup.png)

![Exit with live objects](03-capi/4-exit.png)

![Regression: connection churn](03-capi/5-churn.png)

![Regression: message throughput](03-capi/6-messages.png)

![Live side by side: master left, this PR right](03-capi/7-live.png)

In short:

| | `master` | This PR |
|---|---|---|
| Interceptor, 1 track | 0 of 150 correct; the 100 dropped or replaced packets arrive as sent | 150 of 150 |
| Interceptor, 2 tracks | SIGSEGV in 5 of 5 runs | 300 of 300 |
| `rtcCleanup()` with live objects | no return within 20 s, 5 of 5 | 5 ms (17 ms under ASan) |
| Callbacks during `rtcCleanup()` | none | `RTC_CLOSED` with the user pointer, on both peer connections |
| Exit with live objects | SIGSEGV, 5 of 5 | exit status 0, 5 of 5 |
| Exit under ASan | heap-use-after-free, 5 of 5 | clean, 5 of 5 |
| Peer connection pair, create to delete, p50 / p95 (median of 10) | 10.5 / 60.8 ms | 10.5 / 60.8 ms |
| DataChannel messages through the C API (median of 10) | 436 Mbit/s | 422 Mbit/s |

The message throughput varies a lot between rounds (378–463 Mbit/s on both builds). Paired by round, this PR was
faster in 4 of 10, so the 3% between the medians is noise. The message path does not change; the only difference
there is that the maps are reached through a reference.

Live recording, `master` left and this PR right, the 2-track interceptor, `rtcCleanup()` and exit scenarios one after
the other: [`live/capi-master-vs-pr.mp4`](03-capi/live/capi-master-vs-pr.mp4).

Raw data: [`stats.json`](03-capi/stats.json), [`regression.json`](03-capi/regression.json).

### Run

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/tests
```

End to end, with a release build of each version as `libdatachannel.so` (and optionally an ASan build, prefixed
`asan:`):

```
python3 e2e/run.py <report_dir> 5 master=<master.so> pr=<pr.so> asan:master=<asan-master.so> asan:pr=<asan-pr.so>
python3 e2e/regress.py <report_dir> 10 <master.so> <pr.so>
python3 e2e/report.py <report_dir>
python3 e2e/ui.py <clip.mp4> master=<master.so> pr=<pr.so>
```
