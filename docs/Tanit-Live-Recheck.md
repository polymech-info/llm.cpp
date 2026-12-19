# Tanit Live recheck

19 December 2026 · Desktop node, GPT-Live engine and chat panel

**Fix tab isolation and stop handling before shipping browser sharing.** The previous worker notification bug and the Live UTF-8 cuts are fixed in the tested cases. The new command queue solves the original overwrite race, but startup can still lose Stop or apply On after a newer Off. Keep the WebRTC design. Give each call one owner for media, commands and state.

| Label | Current source | Scope |
| --- | --- | --- |
| Node | `Pasted text(20261219-133139).txt` | HTTP, events and browser frames |
| Live | `Pasted text (2)(20261219-133152).txt` | Windows session and delegated worker |
| Panel | `Pasted text (3)(20261219-133203).txt` | ChatWebPanel_Media.cpp |
| Baseline | `Tanit-Live-CLI-Review.md` | Prior findings and acceptance criteria |

The revised CLI dispatcher was absent. Its blank-input and destination-write fixes remain unverified. All source references below refer to the current uploads. No source was modified.

## 1. Browser frames can cross sharing boundaries

**Reproduced at the source callback · Node 273–285 · Live 1130–1222, 1364–1397**

`g_tab` retains the last decoded frame across source attachments in the same process. Each new worker starts with `seen = 0`. It can copy the previous picture, then the new callback stamps that picture with the **current** generation and time. The later generation check accepts it.

| Test using a tagged frame and a decoder stub | Callback result |
| --- | --- |
| Attach with an empty mailbox | No frame |
| Upload A, attach, then stop | A |
| Attach B without a new upload | **A again** |
| Upload while sharing is off, then attach C | **The late upload** |

This establishes stale delivery to the callback. Actual remote display depends on track readiness and subsequent frames. The last upload also remained on disk as `gpt-live/tab-frame.jpg`. The file is shared by path, while the decoded mailbox exists only in the receiving process. A separate node process cannot feed a panel process through this mailbox.

**Fix first.** Bind uploads to a call ID, source generation and increasing sequence number. Reject uploads while off or for an obsolete generation. Recheck after decode so an older job cannot publish after a switch. Clear pending and decoded frames on stop or detach. Require a fresh frame before reporting sharing. Clearing the mailbox alone does not reject a delayed upload.

**Performance.** Accept bounded JPEG bytes, keep only the newest pending compressed frame, decode it in memory and wake the worker when it arrives. The current path converts base64, writes and reopens a JPEG, decodes under a global lock and polls every 66 ms at 15 fps. It processes uploads even when a newer frame will replace them. Bound decoded dimensions and compressed bytes before expensive work. A binary endpoint can coexist with the JSON route during migration.

## 2. Stop and Mute need a reliable boundary

### Startup and command ordering

**Reproduced with controlled ordering · Live 383–513, 1301–1302, 1593–1608, 1662–1671 · Node 288–373 · Panel 1034–1050**

| Case | Result |
| --- | --- |
| Queue On then Off normally | Both arrived in order. |
| Queue Stop after `run()` starts, before the ICE poll | Stop was detected. |
| Queue Stop after the caller launches the thread but before `run()` takes its timestamp | Startup cleanup deleted it. |
| Let startup claim On, submit Off, then let startup requeue On | The queue delivered **Off then On**. |
| Give sequence 9 and 10 the same timestamp and PID | Filename sorting delivered 10 first. |
| Force both rename and fallback copy to fail against an existing directory | The writer returned success because cleanup cleared the error and the path existed. |

Reserve the session and its cancellation state **before** launching the thread. Signal local stop directly. During startup consume commands once, retain the latest desired video and mute state, and make Stop terminal. Never assign a newer sequence to an older command. For file IPC, separate publication errors from cleanup errors and return the publication result directly. An immediate consumer can claim a successfully published file before `exists()` runs.

The node's Stop endpoint always returns HTTP 200 with success. The panel ignores command errors and immediately joins. A lost stop can leave the caller waiting indefinitely. Even normal shutdown can wait for the blocking POST with its 30-second timeout, an unbounded delegated task and then up to eight seconds for finalization. Signal cancellation from the UI, return promptly, and finish cleanup on an owned background thread. Make HTTP cancellation responsive through [libcurl's progress callback](https://curl.se/libcurl/c/CURLOPT_XFERINFOFUNCTION.html).

### Two small changes verified in isolation

**Live 1804–1852 and 1872–1888.** Stop breaks only the inner command loop. With a ready audio track the harness counted one more pull and one send. Place this immediately after the command loop, before any announcements or media work.

```cpp
if (stop.load() || remote_closed.load())
    break;
```

Mute zeroes new samples only. In a simulated 960-frame stereo Opus packet assembled from two 480-frame reads, the first half still contained speech at the encoder input after mute. Apply this inside the valid mute-state branch, before publishing the new state.

```cpp
if (state == "on")
    std::fill(pcm.begin(), pcm.end(), std::int16_t{0});
mic_muted.store(state == "on");
```

Retesting yielded zero audio pulls or sends after Stop, and zero non-silent frames in the first muted encoder input. This checks local pre-encode samples. It does not establish what a remote listener heard. If the capture host buffers input, also discard any backlog across unmute. The mute is applied to the full mixed stream, which matters if desktop audio should remain audible.

Keep local mute immediate. Separately track the [server mute and unmute acknowledgments](https://developers.openai.com/api/reference/resources/live/primary-websocket) and rejected sends. Live 1104–1106 and 1855–1860 currently ignore those acknowledgments and clear the pending flag before checking delivery.

## 3. Worker ownership improved, callback lifetime still open

**Live 144–222, 334–356, 1515–1579, 1712–1728, 1963–1990.** The worker is joinable, completion now takes the wait mutex and repeated stop calls are guarded. The original forced missed-wakeup test passed five times without a rescue notification.

In a separate test I paused `handle()` after the busy check and before incrementing `outstanding_`. Stop returned while the handler was still inside the method. I kept the object alive in the test. The handler then exited without launching a worker. In the actual shutdown path, `brain.reset()` can destroy it in this interval. The event callback also reads the same pointer by reference while it is assigned or reset. Joining the worker does not drain callbacks.

**Change.** Create the worker owner before applying the remote answer. Let callbacks lock a weak session reference and enqueue work to that owner. Close admission before teardown, cancel outstanding consent and runner waits, gate new media, and stop local capture promptly. Retain the close-event receiver until finalization or timeout. Remove callbacks and drain in-flight calls before destroying their state. The eight-second timeout currently begins only after the agent wait.

**Exception paths.** Node 292–360 reserves `running` before request construction. Injecting a failure there left the flag set. Validate first, then use a rollback guard until the worker takes ownership. Catch exceptions at worker boundaries, and guarantee watcher cleanup on every exit. The panel has similar startup and watcher paths at 1045–1142. A wrong-typed JSON member can throw even with a [default value](https://json.nlohmann.me/api/basic_json/value/). An exception while a watcher or tab thread is still [joinable](https://en.cppreference.com/cpp/thread/thread/~thread) can terminate the process. Add a stopping destructor to `TabFrameSource` and ensure worker ownership is exception-safe.

## 4. One call needs one source of truth

**Node 140–199, 288–396 · Panel 911–941, 1021–1142 · Live 1113–1126, 1702–1781, 1799–1969**

Node, panel and CLI share one status path and command directory. The node's epoch protects its own event list only. The panel can start independently. A second owner can consume commands, replace status or clear pending requests for the first owner. The panel even sends Stop when a completed thread is merely waiting to be joined.

- If only one call is supported, enforce that across processes and return the active session ID. Otherwise namespace every command, status, event subscription and upload by session. Give controls request IDs and distinguish accepted from applied.
- Drive the panel and node from session events. Keep a file snapshot for CLI inspection. Two 150 ms polling loops currently infer readiness from `active`, published before Opus opens and before confirmed transport readiness. A stale active file can survive a startup error. The panel checks the PID and reads the file again, while the node accepts the flag alone.
- Expose connecting, connected, standby, closing, failed and closed. Track video requested, source active and first frame sent separately. A rejected video answer still permits “sharing on.” Handle terminal peer/channel loss even without `session.closed`. Use a heartbeat for usage and record whether finalization was confirmed.
- Keep audio pacing independent of H.264 and directory scans. `claim_commands()` now enumerates the runtime directory every pass. Preserve the latest-frame design, measure audio send gaps and frame age, then decide whether hardware encoding is justified.

## 5. Agent behavior and panel regressions

| Evidence | Finding and next change |
| --- | --- |
| Reproduced · Live 144–175, 1535–1560 | Two different speaker timelines still produce an identical agent prompt. A correction received while busy was rejected. Reusing the same delegation ID after completion ran the stub twice. Preserve ordered timestamped fragments, deduplicate by call and delegation ID, and track revisions for corrections. |
| Source review · Live 229–250, 1549–1560 | The visual handoff still contains text only. Bind a visual action to an authorized fresh frame or UI Automation target and revalidate the window and generation before acting. |
| Source review · Node 155–199, Panel 1052–1092, Live 263–285 and 1726 | The panel clears explicit provider fields and the node copies server settings. Both ignore resolution failure. Live also requires a text API key before trying a worker. Share one launch builder, report unavailable delegation and test local and external runners. |
| Reproduced · Panel 46–49 and 157–170 | Stop dictation A and start B during the 400 ms flush. A's old thread called `close()` on B in the harness. Give each recording its own mic, session, stop flag and generation. Drop obsolete UI callbacks. |
| Reproduced · Live 75–104, Panel 435–451 | All 54 Live prefix and suffix tests passed for accented Latin, CJK and emoji. The separate Realtime task title still cuts a byte sequence at 63 bytes. Reuse a UTF-8-safe helper. Enforce the Live API's separate 500-token append limit. |
| Source review · Panel 744–779, 990–1019 | Detached playback and preview threads retain raw panel pointers. Stop can run while a file is being read, then the old playback thread can still start. Bound preview concurrency, invalidate old requests and tie callbacks to a live panel. |

The Live API describes [delegation timing, client context and append limits](https://developers.openai.com/api/docs/guides/live-delegation). Earlier H.264 format detection, error paths, negative-stride handling and marker startup issues remain in the source comparison.

## Windows release checks

1. Switch tab A off and attach B before B sends a frame. Deliver an old A upload late. The receiver must see only B.
2. Stop immediately after Start, during the HTTP request and while consent is pending. The UI must remain responsive and capture must stop promptly.
3. Exercise panel and node concurrently. Verify that every command addresses the intended session or a second start is refused.
4. Force a disconnect without a final event. Confirm device release, failure reporting and no stale Ready indication.
5. Interrupt a delegated action and rapidly restart dictation. Confirm one intended action and no old callbacks affecting the new recording.

**Verification scope.** Compared the revised engine with the previous source and inspected both new adapters. Compiled selected C++ excerpts on Linux with GCC 14.2 and C++20. Controlled tests used mock media, JSON payloads, agent work and timing hooks. The Windows application, capture drivers, real codec, network transport and live provider were not run. No Windows latency or incident frequency is inferred.
