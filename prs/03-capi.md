# PR 3: C API (proposal)

| | |
|---|---|
| Branch | `pr/03-capi` (not created yet) |
| Base | `master` at `976f5757` |
| State | proposal |
| Requested | by the maintainer on 2026-12-10 ("C API") |
| Fixes | integration 1, 2, 3 (also listed as unit 9, 10, 11) |
| Risk | high: changes object lifetime at cleanup and at process exit |
| Owns | `src/capi.cpp` |
| Shares | `test/main.cpp`, `CMakeLists.txt` (test registration only, own slot) |

All three bugs are confirmed on `master` at the lines below. They hit every application that uses the C API, which
includes most language bindings.

## Problems

### Integration 1: the media interceptor crashes on the first packet

- **Where:** `MediaInterceptor::incoming()`, `src/capi.cpp:316-339`.
- **The bug:** it builds the filtered `result` vector but never writes it back to `messages`. Every message the
  callback lets through has been moved out, so `messages` holds null pointers, which
  `PeerConnection::dispatchMedia` dereferences (`src/impl/peerconnection.cpp`). Dropped messages are not dropped,
  and replacement messages from `rtcCreateOpaqueMessage` are lost.
- **Trigger:** `rtcSetMediaInterceptorCallback` on a peer connection receiving RTP. With two or more tracks: SIGSEGV
  on the first packet. With one track: every packet silently lost.
- **Evidence:** the python-integration scenarios `loss_vp8` and `reorder_vp8`, and their VP9 and AV1 variants,
  crashed until this line was fixed;
  unit reproducer `capi.rtcSetMediaInterceptorCallback_forwards` on `qa/revamp-test-suite`.

### Integration 2: `rtcCleanup()` deadlocks when objects are still alive

- **Where:** `eraseAll()`, `src/capi.cpp:129-148`.
- **The bug:** it clears the object maps while holding the global mutex. Dropping the last reference to a peer
  connection closes it, which fires its state callback; the C wrapper of that callback calls `getUserPointer()`,
  which locks the same non-recursive mutex.
- **Trigger:** `rtcCleanup()` while a peer connection with a state callback exists. `DOC.md` says `rtcCleanup()`
  destroys the remaining objects, so this is the documented use.
- **Evidence:** scenario `cleanup_with_live_peers` hangs (reported after 20 s); unit reproducer
  `capi.rtcCleanup_liveCallbacks`. Stack: `rtcCleanup → eraseAll → ~PeerConnection → changeState(Closed) →
  synchronized_callback::call → getUserPointer → std::mutex::lock`.

### Integration 3: use-after-free at process exit with live peer connections

- **Where:** the static maps and mutex, `src/capi.cpp:28-46`.
- **The bug:** static objects are destroyed in reverse order of declaration, so `userPointerMap` and `mutex` are gone
  before `peerConnectionMap`. Destroying the remaining peer connections fires callbacks that read the freed
  `userPointerMap`.
- **Trigger:** exiting without deleting every peer connection or calling `rtcCleanup()`. Common with Python ctypes,
  where objects held by daemon threads are never cleaned up.
- **Evidence:** ASan `heap-use-after-free in getUserPointer src/capi.cpp:46` when a Python client exits with a live
  connection.

## Proposed fix

1. **Interceptor:** `messages.swap(result);` at the end of `incoming()`. One line.
2. **Cleanup:** `eraseAll()` moves the maps into locals while holding the mutex, releases it, then lets the locals go
   out of scope. Callbacks fired by the destruction can lock the mutex again. The user pointers are cleared only
   after the objects are gone, so the callbacks still find them.
3. **Exit:** put the maps, the mutex and `lastId` into one registry object that is created on first use and never
   destroyed (`static auto *registry = new Registry;`). Nothing in the C API is torn down by static destruction any
   more, so the order no longer matters. Objects still alive at exit are not destroyed, as with any leaked
   allocation; the operating system releases their sockets. `rtcCleanup()` remains the way to destroy them
   explicitly.

The alternative for 3, destroying the remaining objects in the registry's destructor, would run peer connection
destructors during static destruction, when the thread pool and other globals may already be gone. That is riskier
than not destroying them.

## Tests

With the upstream test runner, in a new `test/capi_lifetime.cpp`, through the C API only:

- **Interceptor:** two peer connections with two tracks each, an interceptor that forwards, one that drops every other
  packet, and one that replaces packets with `rtcCreateOpaqueMessage`. Each track receives exactly what the callback
  returned. Without the fix: crash or nothing received.
- **Cleanup:** `rtcCleanup()` with connected peer connections, data channels and tracks that all have callbacks set,
  run on a thread with a deadline. Without the fix: deadlock.
- **Exit:** a child process creates a connection and exits without cleanup; it must exit with status 0. Under ASan
  without the fix: heap-use-after-free.
- **Neighbours:** the same cleanup and exit checks for WebSocket and WebSocketServer objects, since they share the
  registry.

## Open question for the maintainer

Is not destroying C API objects at process exit acceptable, or should they be closed explicitly, for example from an
`atexit` handler registered by `rtcInitLogger` or the first `rtcCreate*` call?
