# Tanit GPT-Live and agent CLI review

19 December 2026 · Windows C++ · Review of the two supplied snapshots

**Keep the single WebRTC connection, the latest-frame slot and the separate agent runner.** The most urgent work is to make stop reliable and prevent repeated actions. For computer use, fix the information passed to the agent before tuning frame rate.

| Source label | Supplied file | Entry point |
| --- | --- | --- |
| Live | `Pasted text(20261219-124637).txt` | `media::llm::gpt_live::run` and `LiveBrain` |
| CLI | `Pasted text (2)(20261219-124721).txt` | `pm_image_cmd_llm_agent` |

Line numbers refer to those files. **Reproduced** means a focused C++ harness using the relevant source excerpts. **Source review** identifies a reachable code path or a missing guarantee. **Verify** depends on a definition, device or runtime outside the uploads. No production files were changed.

## 1. Fix before relying on unattended actions

### 1.1 Blank input repeats the previous task

**Reproduced · CLI 1007–1008, 1100, 1272–1284.** The whitespace branch continues the outer execution loop with the old `current_prompt`. A prompt that sends a message or writes a file could run again on a stray Enter.

I replaced the agent call with a recorder. Starting with `first`, then entering a blank line, a whitespace-only line and `second` produced `first → first → first → second`. The following replacement for the input section produced `first → second`. It keeps the EOF and scheduler behavior. Keep the existing HUD update and assignment to `current_prompt` after this loop.

```cpp
std::string next_prompt;
do {
    std::cout << "> " << std::flush;
    if (!std::getline(std::cin, next_prompt)) {
        if (st.ag_scheduler)
            return run_scheduler_blocking(prov, st.ag_scheduler_timeout_s,
                                          st.ag_scheduler_exit_when_idle);
        return 0;
    }
} while (next_prompt.find_first_not_of(" \t\r\n") == std::string::npos);
```

### 1.2 A successful stop command can disappear

**Reproduced · Live 330–389, 988–1009, 1487, 1516–1528.** All sessions in the same temp directory share one command path and one staging path. A reader opens the command and later removes whichever file currently has that name.

| Controlled sequence | Observed outcome |
| --- | --- |
| Write stop before the startup cleanup at 1517 | Cleanup deleted the pending stop. |
| Read video-off, write stop, then let the first reader remove the path | The reader kept video-off. The later stop disappeared. |
| Make the staging path unwritable by creating a directory there | The stop call printed success and returned 0 with no command written. |

The same loss can affect **video-off**. A success message does not establish that sharing stopped. These tests used the file operations with a Linux file-open adapter and simple payloads. They forced the order of operations without relying on concurrent filesystem timing.

**Change.** Reuse the host's command IPC if it can target one session and return an acknowledgment. Otherwise use a per-user named pipe with a session ID and request ID. Register the endpoint before opening capture devices. Accept stop during startup, including while gathering ICE or waiting for the HTTP request. Return no-session, write failure, timeout, accepted or applied explicitly. Acknowledge video-off after the source has stopped and no in-flight encode can publish another frame from that generation.

If retaining files temporarily, give each command a unique name and claim it by rename before reading. Only delete the claimed file. Preserve ordering, check every write and publish a matching receipt. A lock on the writer alone leaves the read/delete race intact.

### 1.3 Shutdown can hang or access destroyed state

**Reproduced wait failure, plus lifetime risks from source review · Live 129–184, 296–316, 1258–1320, 1430–1469, 1664–1693.**

- The worker detaches with a raw `this`. The waiter checks `outstanding_` under `done_mu_`, but the worker decrements it and notifies without that mutex. I forced completion between the predicate read and the actual wait. The count was zero and the waiter remained blocked after 100 ms. A second notification released it.
- A different interleaving lets `stop()` see zero and destroy the object while the worker still has to call `done_cv_.notify_all()`. The count reaching zero does not establish thread exit.
- The data-channel callback reads `brain` by reference. The main thread assigns it after applying the answer and resets it while events can still arrive. A callback can also pass the stopping check before its work has been registered. The transcript mutex does not protect this ownership.
- The eight-second close timeout starts **after** the unbounded worker wait. The main loop has stopped sending new media, but local capture can remain open throughout the wait. Explicit stop followed by destruction also calls the global abort helpers twice. Verify whether those helpers can cancel unrelated work.

**Change.** Create the worker and session state before applying the answer. Give one owner responsibility for accepting work and entering closing state. Have callbacks enqueue bounded events through a weak session reference. Use one joinable worker owned by the session with a per-task cancellation handle. A `std::jthread` still needs cooperative cancellation of the runner, pending consent and blocking I/O.

On stop, reject new tasks, gate outbound media, stop local capture and signal task cancellation promptly. Send `session.close` without waiting indefinitely for a client task. Keep the event receiver alive for `session.closed` or a deadline. Unregister callbacks, wait for in-flight calls to finish and join the worker before releasing anything they reference. Record unconfirmed finalization distinctly. [C++ condition-variable semantics](https://en.cppreference.com/cpp/thread/condition_variable) · [Live session lifecycle](https://developers.openai.com/api/docs/guides/live-conversations)

## 2. Give the delegated agent the right request

### 2.1 The transcript loses who spoke when

**Reproduced · Live 1276–1319, 191–212, 263–277.** Two different conversations produced exactly the same delegated prompt.

| Conversation A | Conversation B |
| --- | --- |
| User asks to open the project. | User asks to open the project. |
| Assistant asks whether to use the saved version. | User says yes. |
| User says yes. | Assistant asks whether to use the saved version. |

Both become `User: Open the project. Yes.` followed by `Assistant: Use the saved version?`. This loses the distinction between an answer and a statement that came before the question. Reusing the whole snapshot as the stored user turn also repeats old dialogue when memory is loaded on the next task.

**Change.** Retain ordered fragments with speaker, `start_ms`, `end_ms`, arrival sequence and text. Build a snapshot around the delegation's `offset_ms`, account for late or overlapping fragments and preserve the current task state. Store each actual request once. If a necessary detail is missing, clarify before acting. Tie confirmation to a specific pending operation and its current arguments.

### 2.2 Corrections during a task are discarded

**Source review · Live 129–176, 280–304, 1280–1307, 1454–1465.** The second delegation gets a busy response. No code here updates or cancels the first task in response to a correction. For example, “use folder B instead” can be discarded while the operation on folder A continues. A repeated delegation ID can run again after the worker becomes free. A partial summary can also hide the cancellation or error because the reply selects the summary first.

**Change.** Keep one active operation. A FIFO queue for every new utterance could execute old requests after a correction. Track delegation IDs and operation revisions separately. Route corrections and cancellation to the active operation, check the current revision immediately before a consequential action, and suppress obsolete spoken results. Preserve the actual outcome if an action already completed. Do not retry a side effect to recover a missing spoken acknowledgment.

### 2.3 The Live model and the executing agent see different things

**Source review · Live 1129–1142, 1280–1307, 191–212.** Video goes to the Live model. The shown handoff gives the worker a string with no corresponding image, window identity or selected control. The worker might have a separate screenshot tool, but this request does not bind it to what the caller saw. A visually correct answer to “how many fingers?” does not test “click that button.”

For a visual action, attach a recent authorized snapshot or query Windows UI Automation for the chosen window. Record the source generation, window ID, capture time and mapping from the captured region to screen coordinates. Revalidate the target immediately before acting. On video-off or a source switch, invalidate pending visual targets. Keep the fast voice and video path for ordinary conversation. [OpenAI client delegation, timing and video context](https://developers.openai.com/api/docs/guides/live-delegation)

## 3. Correct the session state and error paths

| Priority and evidence | Defect | Recommended change |
| --- | --- | --- |
| High · source review · Live 1322–1337, 1472–1526, 1668–1703 | The ICE wait result is ignored. There is no terminal peer or data-channel failure path in the loop. If the connection dies without `session.closed` and there is no duration limit, capture can continue until local cancellation. The ordinary exit code can also report success after an unexpected disconnect. | Track connecting, ready, standby, closing, closed and failed. Handle terminal peer failure and channel close, with a grace period for transient disconnects. Bound setup separately from call duration. Allow intentional speech standby. |
| High · source review · Live 819–834, 1152–1159, 1420–1439, 1540–1563, 1611–1654 | `answer_video` is diagnostic only. The session can announce sharing with video rejected, no usable source, unsupported pixel format or a repeatedly failing encoder. The SDP helper also accepted a synthetic remote `sendonly` answer to a local `sendonly` offer. | Distinguish requested, negotiated, capturing and sending. Gate on the negotiated track direction, valid source and actual outbound progress. Announce sending only after the new generation produces a frame. Keep voice working on video failure. |
| High · reproduced · Live 71–89, 1278, 1318, 1454–1465 | Both byte-based truncators can split UTF-8. At 1,799 ASCII bytes followed by `é`, the prefix ends with `C3`. With `é` followed by 3,999 ASCII bytes, the tail starts with `A9`. Default JSON serialization can then throw. The 1,800-byte cap also cannot guarantee the API's 500-token append limit. | Clip prefixes and suffixes at valid code-point boundaries. Prefer a brief result with explicit outcome, enforce the token budget and correlate rejections with outgoing event IDs. Do not silently drop serialization failures. |
| Medium · source review · Live 938–963, 1011–1026, 1472–1497, 1558, 1675–1683 | Usage and marker changes reach the file only at startup, video commands or shutdown. Status is active before Opus opens. No-file JSON mode prints prose. The final file cannot distinguish confirmed usage from a timeout with an older usage value. | Publish on transitions and at a modest heartbeat. Include last media progress and `finalization_confirmed`. Return a JSON object for every JSON status request. Use a scope guard for failure exits. |
| Medium · source review · Live 868–926, 1359–1383, 1565–1573 | The marker is requested twice, potentially before any frame is sent. With speech wake enabled a silent test may never wake. If window creation exceeds the one-second poll, startup can join a thread that later enters its message loop without receiving close. | Request the marker once after the first frame, disable speech standby for a silent test, and use synchronized window startup with a cancellable timeout. |

[Live WebRTC video guidance](https://developers.openai.com/api/docs/guides/voice-webrtc?api=live) · [SDP answer directions](https://www.rfc-editor.org/rfc/rfc3264#section-6.1) · [JSON serialization](https://json.nlohmann.me/features/serialization/) · [Live event limits](https://developers.openai.com/api/reference/resources/live/primary-websocket)

## 4. Use one agent configuration across modes

**Source review · CLI 265–306, 320–395, 422–465, 870–920 · Live 191–246, 1360–1382, 1444–1470.** The CLI resolves a launch, then text, microphone and Live each assemble their own turn. Extract a shared builder for effective runner, provider requirements, tool policy, folder, selection, memory and prompts. Apply voice-specific changes after that. Keep the existing consent surface and plugin boundary.

- **Runner selection.** Text permits keyless local providers and selects external runners before its key check. Live requires a nonempty `request.brain.api_key` to construct any worker, independently of the Live connection key. Its runner branch can also fall back to native when an external choice is unrecognized or disabled. Resolve this once and report an explicit unavailable-runner error.
- **Verify policy parity.** The Live path shown does not repeat the text path's explicit allowlist, opt-out and prompt setup. The implementations of `cmd_llm_agent_live` and the launch helpers were unavailable. They may already carry these settings through. Compare the effective turn in all modes with tools disabled, a single allowed tool, MCP disabled and an explicit working folder. Surface policy-load errors.
- **Distinguish trusted instructions from user content.** Live labels any nonempty `request.prompt` as a developer history message. Check the adapter, especially with piped input and embedded files. Send caller material as user content and keep the trusted marker or application instructions separate. [Live session input roles](https://developers.openai.com/api/reference/resources/live/methods/create)
- **Mode selection.** Starting Live is nested under both STT and Live build flags, but its controls use only the Live flag. Microphone mode lacks the dry-run check used by the other voice modes. If the parser permits these combinations, reject unsupported combinations early and make dry runs use the selected mode's configuration without opening devices.

**CLI output failure reproduced · CLI 1236–1264.** The harness wrote to `/dev/full`, which accepts an open and fails the write. It recorded the success log and artifact notification despite the failed output. The CLI would return 0 for an otherwise successful single turn. Check the stream after writing and closing. Publish only a completed output. For replacement, write to a sibling temporary file and commit only after successful close. Report output failure separately so callers can recover the result without repeating agent work.

**CLI overhead · CLI 403–412, 505–580, 1106–1178.** Default logging collects complete tool envelopes, creates JSON for the transcript even in ordinary text mode, copies the result into the log and pretty-prints it. `TextDelta` falls into the log's unknown-event case. Skip or coalesce deltas, bound payloads, use the common log writer and avoid building full JSON when no consumer needs it. The default `agent.json` also truncates prior turns and can collide across processes.

## 5. Performance and media reliability

### Measure audio gaps before changing codecs

**Live 1519–1662.** One loop checks a file, switches sources, pulls and sends audio, converts pixels, runs a synchronous H.264 transform, sends video and sleeps. A 70 ms encoder stall would prevent this thread from polling stop or sending audio for at least 70 ms. This example illustrates the scheduling risk. I did not measure a stall on Windows. Whether the user hears a gap depends on buffering.

1. Give audio a paced send loop driven by available samples. Keep control processing responsive independently of media. Retain the single latest-frame slot and generation check for the video worker. Recheck the generation at the final send boundary after introducing concurrency.
2. Keep the existing software encoder as a baseline. `MFT_ENUM_FLAG_SYNCMFT` selects synchronous software transforms. Hardware transforms need asynchronous handling. Measure the Windows encoder before adding that complexity.
3. Compare audio send intervals with the expected `1000.0 * opus_frames / 48000` ms. Log audio queue age, capture-to-send age, conversion and encode p50/p95/p99, dropped frames, stop-to-capture-off time and close confirmation separately. Measure direct spoken answers separately from delegated tool results.
4. For delegated answers, time agent execution, log persistence, memory append and commentary acknowledgment independently. At Live 249–303 logging and memory calls precede the response. An exception there can turn an already completed action into a generic error. Keep action outcome separate from persistence failure. Persist required action state first. Move expensive diagnostic formatting and writes off the reply path when measurements justify it.

### Focused 720p measurement

Linux x86-64, GCC 14.2, C++20, `-O2`. Three runs per case with 24 warm-up frames and 320 measured frames each. Eight synthetic 1280 × 720 BGR24 buffers rotated through an uncontended vector-based handoff, the separately saved `gpt_live_nv12.hpp` converter and a copy into a preallocated NV12 buffer. Numbers are the range across runs. The exact deployed header and `VideoFrame` storage type were unavailable.

| Operation | Median per frame | p95 per frame |
| --- | ---: | ---: |
| Two BGR copies, conversion and NV12 copy | 2.118–2.195 ms | 2.470–2.577 ms |
| Conversion within that path | 1.870–1.939 ms | 2.177–2.341 ms |
| With a reusable buffer swap in place of the second BGR copy | 2.074–2.095 ms | 2.352–2.451 ms |

If both frame assignments deep-copy at 720p and 15 fps, they copy 82.94 MB/s of payload. The NV12 upload adds 20.74 MB/s. The small measured savings from swapping buffers make this a secondary optimization. The benchmark excludes capture, lock contention, Windows buffer allocation, encoding, networking and inference. It cannot predict end-to-end response latency.

### Encoder and audio checks

- **Live 575–595, 626–717, 1630–1654.** Check each required buffer and transform operation before overwriting its HRESULT. A failed input buffer lock currently falls through to sample creation. Handle `MF_E_NOTACCEPTING` by consuming output and retrying the same input. Preserve individual output sample times and access-unit boundaries if the encoder buffers or returns more than one sample. Apply the Microsoft B-frame count setting before setting output type. Baseline already defaults to zero. Back off persistent open failures and request a keyframe on each new encoder or source generation.
- **Live 485–534.** A synthetic 300-byte length-prefixed NAL begins with `00 00 01 2C`. The heuristic interpreted it as Annex B and changed the 304-byte buffer to 305 bytes. The Annex B control passed. This matters only for encoders producing length-prefixed output. Select the converter from the encoder's output contract.
- **Live 1627–1634.** If the source can supply a negative stride, mapping it to zero bypasses the saved converter's rejection and assumes packed rows. With a padded 2 × 2 black frame the synthetic second-row luma became 178 instead of 0. Normalize the row order and pitch at capture or reject the layout explicitly.
- **Live 1069–1106, 1193–1215.** Verify that desktop and mix modes exclude the assistant's own playback. Standard endpoint loopback includes rendered audio. Play a known signal with the microphone muted and check outgoing PCM. Use process exclusion where supported or a separate render route if self-capture is present.

[Media Foundation enumeration](https://learn.microsoft.com/en-us/windows/win32/api/mfapi/nf-mfapi-mftenumex) · [Microsoft H.264 encoder](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-encoder) · [ProcessInput](https://learn.microsoft.com/en-us/windows/win32/api/mftransform/nf-mftransform-imftransform-processinput) · [ProcessOutput](https://learn.microsoft.com/en-us/windows/win32/api/mftransform/nf-mftransform-imftransform-processoutput) · [Image stride](https://learn.microsoft.com/en-us/windows/win32/medfound/image-stride) · [WASAPI loopback](https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording)

## 6. Suggested Windows acceptance tests

| Exercise | Pass condition |
| --- | --- |
| Stop during ICE, HTTP startup, pending consent, long agent work and a video switch | Capture stops promptly. No new task starts after close begins. No deadlock. Finalization state is explicit. |
| Race video-off and stop, then start a second session | Each request has a matching result. No command acts on a different session. No obsolete video generation sends after off is acknowledged. |
| Drop the data channel without a final event, reject video, fail Opus startup, then unplug the camera | Status distinguishes failed, audio-only and unconfirmed close. Devices are released on exit. |
| Repeat a delegation ID, correct a request during execution, then supply a late transcript fragment | No duplicate effects. A correction cannot authorize an obsolete action. The spoken result identifies the operation that actually completed. |
| Run the same audio workload with video off, a static desktop, a scrolling desktop and an injected encoder delay | Compare p99 send gaps and queue age. Encoder stalls no longer stall audio or stop processing. |

**Review limits.** The two translation units were reviewed in full. Focused harnesses exercised extracted C++ and controlled interleavings. The Windows build, plugin, real devices, WebRTC transport and live provider were not run. No claim is made about the frequency of any race on the target PC.
