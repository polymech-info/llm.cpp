# Tanit Live review for Android and desktop

19 December 2026 · Follow-up to the Chrome host and Live reviews

**Fix three things before release.** Make Stop final even during startup. Keep media and controls bound to one call and source. Keep the desktop event receiver alive long enough to confirm closure. Camera2, H.264 and WebRTC can stay.

## Scope and evidence

| Label | Input | Checks |
| --- | --- | --- |
| Controller | Inline `ChatLiveController` | Lease ownership, startup, stop and mute |
| Chat | Kotlin upload ending in `143534` | Live UI, event routing, background and disposal |
| Preview | Kotlin upload ending in `143551` | Camera2 session, encoder and surface lifecycle |
| Engine | C++ upload ending in `(5)(3)` | Session, tab frames, controls, delegation and shutdown |
| Node | C++ upload ending in `(6)(3)` | HTTP controls, status and events |
| Windows | C++ upload ending in `(4)(5)` | Media Foundation and WIC |
| Linux | C++ upload ending in `143622` | V4L2 capture, image layout and cancellation |

I compared the node and engine with the earlier revision and checked the supplied Chrome host review. No newer Chrome host source was included. Android conclusions come from source inspection and a small model of event order. I compiled selected C++ functions on Linux with GCC 14.2 and C++20, using fake devices, transport, JSON fixtures and controlled callback timing. Test variants were separate copies. No uploaded source was edited.

## 1. Android call ownership

### High · Stop during startup can leave a call running without its preview

**Chat 968, 1462, 1478, 1598, 1655 · Controller `start` and `stop`**

The following order is possible even with only one tap on Start.

1. Compose sets `liveVideo` and `live` true, then schedules the controller start on the IO dispatcher.
2. Stop runs before the worker acquires the microphone. The controller has nothing to release. Compose clears both flags.
3. The queued worker starts the microphone and transport. Its continuation sets `live` true and starts the service. It leaves `liveVideo` false.

The same absence of ownership affects callbacks. Chat 1130 checks only the conversation ID, which can be identical across calls. A late Stop from A can end B. Chat 1473 also reads the mutable conversation ID again when parsing a callback. Audio interruption at 1600 only stops controllers already reporting active.

**Change.** Allocate a unique call ID before permission requests or IO. Capture the conversation and lens at that point. On Stop, synchronously invalidate the ID and signal cancellation, then unwind resources off the UI thread. Check identity after each suspension, after each blocking native operation and before dispatching every event. A late success must release only the resources it acquired. Cancelling a coroutine alone cannot prevent an already running native call from returning successfully.

### High · Mute can target the wrong transport

**Chat 2565, 2574 and 2589 · Controller `start`**

During startup the UI can report muted while `liveController.active()` is false. The handler then calls `voiceController.setMuted`. There is no replay to Live on activation. Speaker routing has the same selection issue, and the controller ignores the result of `setSpeaker(true)`.

Select the transport when starting the call. Store the requested mute and speaker state against that call. Apply mute before the first outgoing audio sample, including audio already buffered during startup. Keep the UI in a pending state until the transport confirms the change. If the transport cannot start muted, gate outgoing audio until configuration completes.

Expose observable state such as `Starting`, `Connected`, `Stopping`, `Failed` and `Idle`. Derive the preview, controls and notification from it. Assigning `live = true` a second time gives Compose no new value to observe. Unless `LiveTalk.active()` itself reads observable state, the preview can remain in preview-only mode.

### High · Release and native stop need the same ownership check

The failed-open branch calls unconditional `AudioCoordinator.release(context)`. Normal Stop calls the global `nativeCaptureStop()` before checking the lease in `releaseIfCurrent`. A stale owner can reach the native stop even if coordinator release is rejected. Exceptions during native startup, JSON parsing, transport startup or teardown can also skip cleanup.

Use one lease per attempt and a native stop operation that checks the token atomically. If JNI cannot take a token yet, serialize ownership changes and capture operations in the coordinator. Keep the cancellation signal independent of slow startup. Use guaranteed cleanup on failure and cancellation. Remove duplicate teardown paths in Chat 361 and 1618 once one owner handles disposal. Confirm that `LiveTalk.stop()` cannot block the main thread.

### Medium · Some Live operations still go to Realtime

Chat 1223, 1307 and 1327 route delegated cancellation and selection updates through Telecom or the voice controller. The supplied Live controller exposes neither operation. Check whether `PhoneHost.cancel()` reaches the Live worker. Add explicit Live operations for supported features. On terminal disconnect, retire the matching `voiceTurnToken` even if `AgentDone` never arrives. Otherwise the shared running state can keep chat busy.

## 2. Android camera

**High · Preview 62, 82, 139, 149, 186, 200, 217 and 239**

The UI can release the surface, reader and encoder while the camera handler acquires or encodes an image. An old open task takes a *new* generation when it executes. It can therefore close a replacement camera and use a newer surface with an older lens. [HandlerThread.quitSafely](https://developer.android.com/reference/android/os/HandlerThread) allows already-due work to finish. Surface destruction does not itself invalidate the generation.

- Confine camera, capture session, reader and codec operations to one serial owner. Capture a ticket **before posting** work. Validate the call, lens generation and surface identity before closing anything, on each callback and before sending encoded output.
- Make attachment idempotent for the same view and texture. The [AndroidView update callback](https://developer.android.com/develop/ui/compose/migrate/interoperability-apis/views-in-compose#views-in-compose) can revisit an available view. The current path releases the surface and queues another open. Avoid reopening the device solely because the transport became ready.
- On encoder failure the code continues with preview alone and Chat 2599 only updates status. Explicitly turn off outgoing video and show **Audio only** or end the call. Track preview available, encoder ready and first frame sent separately.
- Select a supported [preview and YUV output combination](https://developer.android.com/reference/android/hardware/camera2/CameraDevice) with a lower-resolution fallback. The size picker only queries `SurfaceTexture`. Apply [rotation and aspect correction](https://developer.android.com/media/camera/camera2/camera-preview#textureview) independently of the mirrored selfie preview. Verify outgoing orientation and timestamps across a lens flip.
- Decide explicitly what happens on Home and screen lock. Chat 1606 preserves voice. If the preview disappears, stop video transmission, signal video off and require an appropriate resume action. A missing preview is insufficient evidence that capture has stopped.

## 3. Desktop session regressions

| Priority and location | Observed behavior | Recommended fix |
| --- | --- | --- |
| **High** · Engine 1748, 2220, 2229, 2254 | The code passes null callbacks to the event receiver before sending `session.close`. The only handler for `session.closed` and final usage is gone. Capture shutdown follows an unbounded worker wait and the eight-second close wait. | Gate media immediately, release local devices promptly, reject new delegations and retain a receiver for terminal events. Bound worker shutdown. Detach and drain callbacks after finalization. Skip waiting when closure cannot be delivered. |
| **High** · Engine 1758, 1966, 1985, 2197 · Node 352, 370 | When `session.started` arrived after the first snapshot, 20 watcher reads still saw `connecting`. Mute finally caused Ready. Video was reported on with a rejected video answer. The watcher accepted another call's snapshot and missed changes to the generation alone. | Publish on actual transitions. Match the expected call ID, include generation changes, publish pending controls after applying them and expose first successful video send separately. Drive the node directly from session events. Keep a file snapshot for CLI inspection. |
| **High** · Engine 1387, 1442, 1444 · Node 331, 418 | Stop issued after acceptance but before worker initialization was lost. Startup deleted the command and reset the local flag. The HTTP controls still do not validate the caller's call ID. | Reserve the call and its cancellation state under the admission lock before launching the worker. Bind Stop, Mute and Video to it. Do not clear cancellation in the worker. |
| **High** · Engine 415, 1467 | A missing or unreadable status file returns null JSON. The cleanup destructor calls [value on a non-object](https://json.nlohmann.me/api/basic_json/value/), which can throw and terminate the process. | Guard object and field types, check status writes and isolate all fallible file work from mandatory, non-throwing cleanup. |
| **High** · Engine 502, 556 | A PID check followed by a file write allows two simultaneous starters. The consumer deletes a claimed file before checking its target. The test lost A's targeted mute when B read the directory first. | If only one desktop call is supported, enforce it across processes with a named lock. Otherwise give each call its own command directory and status. |

**Close test.** With a fake peer that replied immediately, the current ordering consumed 8,000 ms on a virtual clock and reported failure. Moving receiver removal after the wait delivered the reply, retained 42 synthetic usage seconds and consumed zero simulated wait. This measures the control flow only.

## 4. Tab frames can still cross calls

**High · Engine 1281, 1304, 1330, 1546 · Node 283**

Ordinary stale generation and duplicate sequence checks passed. Clearing the mailbox removed the previous image. Two gaps remain.

- An untagged upload was accepted after switching shares. The previous Chrome host sends only `image`. Deploy the sender update together with enforcement.
- I paused decode for A, generation 1, sequence 7. B then began with its own generation 1. A's decode completed and passed the second check, which compares only the generation and sequence. B's first callback received A's frame. B's actual sequence 1 was then rejected.

Require nonempty call identity and positive generation and sequence. Generate a unique server-side share identity, including across node restarts. Validate it both before decode and at publication under the mailbox lock. The guarded variant rejected both stale uploads and accepted B's first frame. Ensure the node announces the new generation when the source changes while video remains on.

## 5. Capture backends and performance

| Area | Finding |
| --- | --- |
| **Windows 345** | [Lock2D](https://learn.microsoft.com/en-us/windows/win32/api/mfobjects/nf-mfobjects-imf2dbuffer-lock2d) gives the displayed top row. A three-row negative-pitch fixture produced byte offsets 32, 24, 16 for a 24-byte image. Use `pScan0 + static_cast<ptrdiff_t>(row) * pitch` for both signs. The corrected offsets were 16, 8, 0. Validate flat-buffer length and actual stride at 362 as well. |
| **Linux 666** | Timeout and cancellation join the capture worker while holding the mutex needed by the first-frame callback. The controlled cancellation stalled in all three runs. Unlock before stopping. The guarded variant returned in all three. |
| **Linux 109, 201 and 532** | YUYV ignores the negotiated [bytesperline](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-v4l2.html). Row two of a padded black/white fixture decoded black. Passing the negotiated stride restored white. Validate dimensions, pair alignment, bytes used and mapped length. Both image-loading APIs still explicitly return unsupported on Linux. |
| **Windows 883 · Engine 1318** | In-memory WIC decode removes the temporary JPEG. The dimension limit still runs after the full BGR allocation and pixel copy. Check dimensions on the decoder frame before conversion and allocation. Bound encoded input before base64 decoding as well. |
| **Engine 1247, 1579 and 2154** | Three full BGR copies at 1080p and 15 fps amount to about 280 MB/s of copied payload if every frame reaches all stages. Use immutable shared frames or move ownership. Cap pending compressed uploads before decode. Keep H.264 work and directory scans off the audio timing loop. At 15 fps, measure actual audio send gaps and frame age before changing codecs. |
| **Engine 159, 1708 and 1790** | A new delegation synchronously joins the previous worker on the message callback. The test blocked until the old worker was released. The ordered transcript also grows without a bound. A 100,000-byte fixture produced a 109,563-byte goal despite the two 4,000-byte tails. Queue replacements on a worker and bound the ordered transcript actually used to build the prompt. |
| **Preview 236 and 308** | The encoder receives a 15 fps setting. The camera request has no explicit rate selection and every available image reaches the encoder path. Measure actual input and output cadence. If conversion dominates, evaluate a [MediaCodec input surface](https://developer.android.com/reference/android/media/MediaCodec) and keep a bounded fallback. |

## Keep the improvements

The new code forwards the chat session ID, rejects ordinary stale tagged frames, keeps the latest startup video choice, reports failed command writes and checks Stop before the next media work. In the repeated tests, a consumed Stop produced zero further pulls or sends, and the first muted encoder input had zero non-silent samples. Keep those changes.

## Device checks before release

1. Delay startup, press Mute and verify the first transmitted audio sample. Repeat with Stop during permission, acquisition, native open and transport startup. Confirm microphone release and no late service restart.
2. Restart in the same conversation and inject an old Stop. Flip lenses rapidly, rotate, lock and return. Confirm the remote frame matches the selected camera, with no stale frames or timestamps going backwards.
3. Start desktop Live without touching any controls. Check Ready, switch tab sources, then stop under load. Measure device release separately from remote usage confirmation. Repeat with the network disconnected.

**Limits.** The Android SDK, Kotlin compiler and physical devices were unavailable. The implementations of `LiveTalk`, `LiveH264Encoder`, `AudioCoordinator` and the JNI capture layer were absent. Verify their internal cancellation, mute, rate limiting and lease guarantees on device. The native tests did not exercise Windows drivers, the actual WebRTC library or a live provider.
