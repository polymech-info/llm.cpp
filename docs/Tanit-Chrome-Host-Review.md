# Tanit Chrome native host review

19 December 2026 · Windows C++ · GPT-Live, Realtime, text chat and command dispatch

**Fix call ownership and cancellation first.** Chrome can announce that a call ended while the node may still be capturing. A separate command fallback can attempt the same action twice. Keep the native host, local agent and HTTP event streams. A focused change to who owns each operation will address most of the serious failures.

The host references below use the 2,536-line upload `Pasted text(20261219-135728).txt`. The node and engine references use the earlier uploads ending in `133139` and `133152`. Cross-component findings assume those versions are still paired. The extension's JavaScript was unavailable, so the results describe messages emitted by the host. No source was changed.

## 1. Treat Stop, loss of contact and completion as different events

**High · Host 625, 1713, 1858, 1924, 2296, 2325 and 2335 · Node 295, 358, 366 and 396**

| Scenario | Host result in the test |
| --- | --- |
| Stop with agent unavailable | Zero HTTP requests, `ok:true`, `liveDone` |
| Stop with transport failure, HTTP 409 or HTTP 500 | Each emitted `liveDone` and acknowledged success |
| Mute or Video with HTTP 200 and `ok:false` | Both acknowledged success |
| Start a second time and receive HTTP 409 | Closed the first subscription and emitted `liveError`, then `liveDone` |
| Lose the stream after HTTP 200 and `liveReady` | Emitted `liveDone` without `liveError`. Realtime has the same fallback |
| Close the panel when attached to an external agent | Closed the event request, sent no Stop and left the Live generation valid |

A receipt acknowledgment can be useful. The serious issue is the terminal event. The previous node runs the call independently of its subscribers. An event connection can end while the call continues. Its Stop endpoint also reports success even if `request_stop()` fails to enqueue the command. The engine can discard an early Stop during startup cleanup. Checking the HTTP status alone cannot establish that the microphone or screen capture stopped.

**Change the contract in this order.**

1. Reserve a call ID before starting the node worker. Bind the subscription, controls, frames and terminal event to this ID. Keep the existing stream on a duplicate Start. Return a conflict for a different owner.
2. On Stop, target the existing call without spawning a new agent. Keep listening, report `stopping` and return the actual enqueue result. Emit `liveDone` only after confirmed shutdown. If contact is lost, show an unconfirmed state, reconnect and reconcile with session-specific status. The previous global status file cannot identify the call reliably.
3. On panel close, stop a Chrome-owned call even when the process is external, unless the user explicitly chose background continuation. Preserve other clients' calls. Invalidate the old Live generation during teardown. A short renewable ownership lease can cover a host crash.

The node already emits a terminal event after `run()` returns. Use it. Preserve a bounded, sanitized error body for non-200 responses in `http_exchange` so the Start handler can read the node's conflict reason.

## 2. Give every request a single owner

**High · Host 195, 259, 291, 323, 1460, 1590, 1673 and 2492**

The host opens WinHTTP synchronously, sets an [infinite receive timeout](https://learn.microsoft.com/en-us/windows/win32/api/winhttp/nf-winhttp-winhttpsettimeouts) for streams and publishes a raw request handle. A different thread can close it while the reader is still in a WinHTTP call. The mutex only protects assignment to the slot. [Microsoft's concurrency rules](https://learn.microsoft.com/en-us/windows/win32/winhttp/concurrency-in-winhttp) prohibit this close during a blocking synchronous call.

Two controlled orderings exposed separate problems. Stop called close while the mock query was busy. In another run an old worker paused before publishing its handle, resumed after a new subscription began, overwrote the new handle and cleared its slot on exit. Changing the generation after the first event in a batch also let the next stale event through.

Use a request object per stream. Serialize start, cancellation and close on its owner. Validate the session and generation when registering the request and when dispatching each event. For long streams, use asynchronous WinHTTP with cancellation after an API call returns and keep callback state alive through [handle closing](https://learn.microsoft.com/en-us/windows/win32/api/winhttp/nf-winhttp-winhttpclosehandle). A synchronous implementation needs bounded waits and owner-only close. Holding the global mutex across a blocking read would stall controls.

## 3. Prevent late prompts and duplicate commands

**High · Host 1194, 1224, 1271, 2051, 2492 and 2509**

- **Text Stop can be lost.** I triggered Stop while `/v1/models` was being read. The worker reset the shared cancel flag, posted the prompt and reported success. Every Send starts a detached worker, but all share one cancel flag and stream slot. Admit one turn at a time for now. Allocate its cancellation state and unique ID before starting the worker, check it after setup and before sending, and retire only that turn's state. An isolated pre-send check reduced the test from one completion POST to zero. That check alone leaves overlapping turns unresolved.
- **An uncertain HTTP result triggers desktop IPC.** A simulated timeout, HTTP 500 and invalid HTTP 200 body each invoked `command_run_via_cmd_ipc`. If the first execution succeeded and its reply was lost, the action can run twice. The test established a second dispatch attempt. The command implementation and any downstream deduplication were unavailable. Use IPC only on an explicit, valid `needsUi` result or a known legacy capability established before dispatch. Give each invocation an ID shared across transports.

The isolated explicit-fallback variant made zero IPC attempts for errors, malformed replies, truncated replies and ambiguous 404s. A complete `needsUi` response still made one attempt. Preserve compatibility by negotiating legacy support on connection.

## 4. Remove repeated work from browser frames

**Host 220, 239, 921 and 2356 · Node 273 · Engine 1130**

For 100 simulated `liveFrame` messages I counted 100 agent checks, 100 WinHTTP session opens, 100 connection-handle creations and 100 listener PID checks. A successful PID check normally calls `GetExtendedTcpTable` twice while the shared mutex is held. These are call counts. They do not measure TCP handshakes or Windows latency.

- Reuse the WinHTTP session and connection for the authenticated agent's lifetime. Keep per-request handles, executable and listener identity checks, and disabled redirects. Discard the connection on process or configuration change.
- Use one frame upload in flight and one replaceable pending frame. Drop stale frames before serialization. Give Stop and Mute independent dispatch so a slow frame cannot occupy the control path. Do not start a new agent to deliver a delayed frame.
- Include the call ID, source generation and frame sequence. Reject stale uploads at the node before and after decode. The current host sends only `image` and even acknowledges a rejected HTTP 400 frame. The previous node decodes base64 and the engine uses a temporary JPEG file. Move to in-memory decoding next.

Measure capture-to-send frame age, dropped frames, Stop-to-device-release time and p95 control latency under a slow upload. Use those numbers to decide whether changing the image transport is worthwhile.

## 5. Smaller defects with concrete tests

| Location in host | Result and action |
| --- | --- |
| 1045, 1283, 1527, 1648, 1727 | Four parsers split only on two LF bytes. A two-event Live fixture worked at 78 of 78 LF split positions, 0 of 82 CRLF positions and 0 of 78 CR positions. The supplied node emits LF. Use one bounded incremental [SSE parser](https://html.spec.whatwg.org/multipage/server-sent-events.html#parsing-an-event-stream) supporting all three endings and incomplete chunks. |
| 1067, 1152, 1156, 1302 | A partial text response with a clean EOF was finalized successfully. Make completion sticky, require a protocol terminal marker and preserve partial text as interrupted. The isolated change prevented false completion. Inspect usage before returning on empty choices. This restored the usage event in the [streamed usage fixture](https://developers.openai.com/api/reference/resources/chat/subresources/completions/methods/create/). Request usage where supported. |
| 1156 and 2521 | A present but null `delta.content` can throw from [JSON value extraction](https://json.nlohmann.me/api/basic_json/value/). Check the type first and catch exceptions at detached worker entry points. Guarantee one completion and cleanup per turn. |
| 1347 and 1421 | A second caller observed an empty work directory while the first initialized it. Use synchronized initialization with a retry policy. In a separate filesystem test, requesting missing `missing/report.pdf` returned `other/report.pdf`. Require the actual path or ask the user to select a replacement. |
| 131 and 157 | Debug lines are clipped at byte 1,024, which can split a UTF-8 character. The pipe reader can grow without a newline. Bound pending input and truncate only at a character boundary. |
| 1785 | Cancel with an owner window called the picker twice. Excluding [the cancellation HRESULT](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-imodalwindow-show) from the retry reduced the count to one. |
| 2114 and 2525 | Search cancellation acknowledges success without cancelling anything. Unknown message kinds also succeed. Implement cancellation by request ID or return an explicit unsupported result. |
| 2306 · Node 155 · Engine 135 | The host sends `chat_session_id`. The previous node ignores it and the delegated worker creates a new session. Decide whether Live should continue chat context and implement that mapping explicitly. Keep the capture ID separate. |

## Verification boundary

I compiled extracted host functions and dispatch branches with GCC 14.2 and C++20 on Linux. Tests used deterministic scheduling hooks, fake WinHTTP and process calls, JSON fixtures and a temporary filesystem. The small fix experiments ran on separate copies. No Windows application, physical microphone, camera, Chrome extension or live provider was run.

**Windows release check.** Start against an external agent, retry Start, interrupt the event stream and close the panel. Verify the call ID and actual device release independently of the UI. Repeat with a different client owning the call. Then delay a frame upload and stop during startup, preset lookup and streaming. Confirm that old work cannot affect a new session.
