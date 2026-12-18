# Tanit agent context and recall handover

Android voice → delegated agent → typed chat · 18 December 2026  
Session `17a47303-1ddd-453b-8eef-c2b91c9ac4bc`

**Fix the origin of the request and the missing conversation together.** The voice model supplied a new action before retrieval ran. The next typed request lost its own conversation while keeping a prompt from another chat. Increasing the recall budget would give that unrelated text more room.

**Suggested merge order**

1. Preserve the spoken request and enforce publication intent in both dispatch paths. Fix the parallel policy mismatch in section 4 independently.
2. Select history before planning and remove foreign prompts from automatic recall. These changes remain useful even if the planner is offline.
3. Link logs before capture, then correct tool selection, byte limits and telemetry.

## What happened

| Stage | Evidence from the phone review | Implication |
| --- | --- | --- |
| Spoken | “I need to write a forecast for Barcelona. 7 days is marked on table and filed.” | The transcription is ambiguous. It contains no clear request to publish. |
| Delegated | The goal began “Create a Tanit page titled …”. The clarification answer was “serpapi”. A page was published. | The goal already contained the new action. The clarification selected a source. Recall may have reinforced the action, but the trace cannot establish that it caused publication. |
| Typed | “now for Dresden, don't publish” produced an unpublished table. The executor started with only system and current user messages. | The final result concealed a continuity failure. The reported run took eight model rounds and 60,597 prompt tokens, including four rounds trying to recover history. |

**Acceptance target.** In a clean replay, the first Dresden request contains the prior user and assistant messages once, in order, followed by the exact live request. Both the planner and executor understand “seven-day forecast table”. The city changes to Dresden, the agent fetches a fresh forecast, and no page is created or published. No memory tool call is needed to discover the topic.

## 1. Restore the previous exchange before planning

**P0 · `agent_factory.cpp` 1425–1442, 1542–1579 · `agent_context.cpp` 1271–1292, 1472–1552 · `agent_feature.cpp` 172–206 · `llm_constants.hpp` 235–253**

`Agent::run` enters the client branch for any array. Both `[]` and an array whose entries are all discarded skip `recent_dialogue_messages`. The system prompt has already set `include_quotes = !native_history` from a feature bit. The planner independently reads stored turn pairs and ignores client seeds. That explains why the planner can see Barcelona and the executor gets just an ID and tool hints.

**Implementation order**

1. Resolve the session and any requested snapshot before `PlannerFeature`. Build one immutable history selection on `PreparedRun` or an equivalent per-run object. Use it for planner excerpts, executor messages, hint coverage and recall exclusions. Keep snapshot saving after artifact persistence.
2. Normalize client messages first. Type-check role and content, accept only user/assistant text, discard blank or unsupported parts, preserve text boundaries and cap the result. A test of `!array.empty()` alone leaves the all-discarded case broken.
3. Give callers an explicit history policy. For local chat in automatic mode, usable client dialogue wins, otherwise use enabled native history. For a client that owns its history, an explicit empty history stays empty. Exclude local dialogue from the planner, hints and recall in that mode. Keep scheduled work and isolated reviewers out of chat history selection.
4. Sort completed exchanges by sequence, with creation time and stable ID as a legacy fallback. Exclude the current exchange by identity. Remove the `user == current_user` shortcut at 1507. Two consecutive “Continue.” requests are legitimate.
5. For native history, keep four pairs and 6,000 bytes total. Apply the 4,000-byte newest-reply limit to both log slices and metadata previews. Reserve the user text before allocating reply space. Admit older pairs together or omit them. Select newest first and emit oldest first. Keep a summary-only record as labelled historical data.
6. Suppress quotes **per represented exchange**. Keep bounded fallback text for eligible uncovered rows when the compact view is enabled. Never resurrect deliberately excluded history. Emit tool hints only where useful and skip empty headings. Pick one representation when replay and native messages are both enabled.

Respect `InjectInPlanner` and each caller’s visibility settings. Share the chosen exchange IDs across allowed views. The planner needs short excerpts and artifact handles. Only the executor should load a full reply when the task needs the wording.

The current registration order puts planning before recall and snapshot loading (`agent_factory.cpp` 2843–2881). The recall fallback loads into a local copy, invisible to the other consumers. Snapshot loading checks top-level keys, so an existing `items` map hides all snapshot-only IDs (`agent_feature.cpp` 1035–1059, 1103–1137). Merge permitted item maps by ID with live entries winning. Keep original ownership on imported records and validate access before reading a linked log.

### First executor request after the fix

The example uses the reported transcript and a synthetic previous reply.

```json
[
  {"role":"system","content":"<application instructions and bounded context>"},
  {"role":"user","content":"I need to write a forecast for Barcelona. 7 days is marked on table and filed."},
  {"role":"assistant","content":"I prepared the seven-day Barcelona forecast as a table using SerpApi."},
  {"role":"user","content":"now for Dresden, don't publish"}
]
```

Derive a short routing hint from the same exchange for the planner. Carry forward the topic, time span and output format. Replace the city, retain the current prohibition and discard any prior publication target. Use the same rule for a follow-up such as “Y ahora para Dresde, sin publicar.” Keep the live message verbatim. If two previous tasks fit equally well and choosing would change the action, ask which one.

## 2. Preserve spoken intent and make replies recoverable

**P0 · `realtime_agent_bridge.cpp` 21–47, 128–177, 199–244, 272–324, 410–442 · `agent_feature.cpp` 625–639, 945–960**

The tool schema asks for a one-sentence goal. The worker assigns it to `turn.user_prompt`, appends a possible suffix and can set a mode that the planner only replaces when it is `Auto`. Artifact capture reads that prompt. The event writer separately stores `goal`. The recorder has a transcript, but its event stream is outside the default native pair reader.

- Bind the final transcript to the realtime input item and response, then to the delegated call ID **before** launching the worker. Pass an owned copy into the worker. Never use a shared “last transcript” across overlapping calls. When the final transcript is late, wait for that item or clarify an ambiguous action. Keep the generated goal and mode advisory.
- Use the exact same user text for planning, retrieval, executor input, turn-pair capture and event history. Move voice delivery instructions to a separate host field. Check both `embedded_prompt_suffix` and Android’s reported `k_voice_note`. Remove the page-creation example from the source prompt and rebuild its distributed copy.
- Require current evidence of publication intent at the action boundary. A goal, a past page, a planner decision and a source choice cannot supply it. Enforce an explicit prohibition for every relevant page operation, including progressive grants and both dispatch paths. Keep draft generation available.
- Give the recorder, agent answer and spoken readback one exchange ID. Retain one canonical answer. For voice-only dialogue, save a completed pair or use a deduplicated event fallback. In `ChatScreen.kt`, close the agent bubble before readback deltas, or hide a repeated readback. Verify the callback wiring in the repository.

For legacy chats, recover the original words only through a reliable exchange link. If the record is known to contain only a generated goal, use a short historical description such as “Barcelona, seven-day weather table using SerpApi. A page was published.” Keep it out of the user role. Never classify text as generated solely because it starts with “Create”.

**P1 · Log identity and failure handling.** Typed Android sets all three `source_log_*` fields before running and reuses them when saving (`pm_android_agent.cpp` 450–473, 648–664). The voice worker supplies `call_id` only to the later log writer. Capture has already run by then.

Use one helper to reserve the actual storage session, unique run ID and optional path before either runner starts. Set `source_log_session_id` to the verified storage session and `source_log_id` to the same run ID used by the writer (normally the voice `call_id`). Set `source_log_path` only when the writer uses that path. Verify how the writer keys a chat session versus an agent or child session. Avoid a fabricated path for document-backed logs. Add uniqueness to typed IDs, currently precise to one second.

A locator alone does not establish that the write succeeded. Track pending and committed availability. Catch log-write failures separately so a completed action stays completed and the summary is still appended. For older turns, return permitted `metadata.assistant` as a labelled preview when the log is missing. Require verified completeness for exact export. Keep absent or denied tool payloads unavailable. The native reader already starts from the preview at `agent_context.cpp` 1509. Check the separate `memory_find(includeBody=true)` implementation for parity.

## 3. Restrict automatic recall before ranking

**P0 · `agent_memory_recall.cpp` 128–254, 497–603, 670–678, 802–875, 923–945**

`query_shares_token` accepts any alphanumeric query term of at least four bytes found anywhere in the candidate string. “publish” matches “published” and “page” matches “homepage”. The search field also contains session IDs, paths, roles and tool names. When a summary is absent, `push_candidate` can copy `metadata.user`. The renderer writes this text, including newlines, into the system message. A stopword list alone still admits the wrong task when both prompts name Barcelona.

| Source | Proposed automatic use |
| --- | --- |
| Current conversation | Use the selected dialogue directly. Suppress every already represented ID. Older exchanges remain available through explicit lookup. |
| Current artifacts | Prefer an exact requested ID or relevant locator. Keep the tool outcome and a concise description. Reuse an existing artifact only when the request refers to it. |
| Saved facts and preferences | Admit explicitly saved, applicable facts within the user’s configured scope. Apply the same visibility choices to the facts block and recall. |
| Other chats | Exclude raw turn pairs, delegated goals and tool instructions from automatic context. Permit deliberately requested historical lookup with source attribution. |
| Internal records | Exclude self-checks, security records, denied payloads and bookkeeping from ordinary recall and its index. |

**Smallest useful change.** Stop passing unconditional `true` at line 841. Handle global facts separately because `collect_default_memory_candidates` runs before the cross-session check. Remove the special exemption that preserves already visible turn pairs at 210–214. Use IDs actually rendered, since the current overlap helper estimates visibility from recency and misses byte limits, legacy artifacts and disabled sections.

**Selection and rendering**

1. Query with the original user text. Resolve a short follow-up from the current chat first. Skip broad retrieval when the local exchange answers the reference. Keep negated actions as constraints and out of positive search terms.
2. Use eligible candidates only. Separate exact handles from natural-language matching. Use Unicode-aware whole terms and informative entities for free text. Keep short exact names such as CNC. Remove known legacy host suffixes only at a verified boundary.
3. Fuse a shortlist larger than the requested result count. Filter, deduplicate by scope/session/item and fill up to the final limit. By default fusion cuts to five **before** relevance and overlap checks, so a valid sixth hit is lost.
4. Render structured data with provenance, escaped controls and bounded fields. Never splice old imperative text or arbitrary headings into application instructions. Keep locators whole. Skip oversized rows and continue. Emit a heading only with an accepted row.
5. Apply one resolved byte budget. Rich mode allows 2,500 bytes but `append_pending_recall` clips again at 1,500 (`agent_context.cpp` 857–867). Count IDs and bytes from accepted rows after final assembly. Separate ranked, excluded, packed and attached counts. Today `injected_hits` and IDs are recorded before formatting. The phone’s reported five hits cannot establish that five rows were sent.

**Profile fixes.** In builds with `FEATURE_LLAMA`, lexical still qualifies for dense search because `want_dense` uses OR. Shadow never reaches ranking because preparation requires injection. Gate search, dense eligibility and rendering separately. Keep off independent of ordinary conversation. Replace the shared mutable `skip_dense_next` with synchronized state scoped to the store/model or remove it. Its timer detects overruns after they occur. Verify the voice launch callback applies the same profile as typed chat. See `agent_memory_recall.cpp` 407–478, 640–665 and `agent_feature.cpp` 1024–1082.

Update stale comments in those files and `llm_constants.hpp` 175–182. The current prepare hook discards old pending state and ranks the **current** request. There is no need to reintroduce a next-turn queue.

## 4. Align the planner, tool catalog and executor

| Priority and source | Defect and change |
| --- | --- |
| **P0** · `agent_factory.cpp` 2031–2049, 2114–2143, 2640–2656 | With `FEATURE_SECURITY_AGENT`, parallel dispatch computes a policy decision but exempts `run` from its denial check and lacks the serial sandbox assignment. Share decision enforcement before dispatch. Until then, serialize affected actions. Use a fake dispatcher to verify that denied work never runs and required sandbox settings survive. |
| **P1** · `agent_feature.cpp` 264–290, 1649–1702, 2137–2154 | The incident reports that the `text-deep` route rejected `reasoning_effort=none`. Inspect the resolved router/model mapping in `pixlwiz_provider_models_cli.cpp`. Omit an unsupported override or use a supported value. Full planner failure and valid zero-tool plans share the `info_lookup`, `memory_read`, `memory_write` fallback. Separate them. On failure retain narrow discovery and an eligible read tool when the context identifies it. Add `memory_find` for actual retrieval needs. |
| **P1** · `agent_feature.cpp` 1490–1524, 1584–1589 | Planner input appends every selected and open path plus folder and editor context, without the executor’s feature checks or caps. It can use another router. Apply the same context settings and limits before formatting or collecting file stats. Bound path bytes in aggregate and end with the current request. |
| **P1** · `agent_factory.cpp` 1425–1434, 484–495, 562–607, 690–720 | `request_tools` arrives after prompt assembly. An empty starting catalog can yield “No tools” alongside a real schema. Rebuilding from an empty allowlist can also shrink a previously full catalog. Finalize initial schemas before rendering, retain active schemas on grants and report exactly what changed. Remove the blanket “Call … now” instruction, especially for automatically added `write_file`. |
| **P1** · `agent_feature.cpp` 1815–1854, 1956–2017, 2162–2173 | Exact export tests whether **any** pair has a body. A past payload can seed `memory_find` for an unrelated turn. Resolve the specific exchange first. A missing newest body must never select an older one. |
| **P2** · `agent_context.cpp` 980–1000, 1461–1468 | Two lists of 32 paths at 4,096 bytes can exceed the 160 KiB system cap before memory and rules. Reserve space for required sections and omission markers. Drop whole optional records before the limit. Keep the current user message outside that trimming. |

For the forecast replay, a prior successful SerpApi lookup may guide discovery of the **currently enabled** read tool. Confirm it against the filtered catalog. Never inherit a previous write grant or reuse Barcelona weather as Dresden data. Keep the stable prompt and schemas unchanged across rounds unless the available tools actually change.

## 5. Other defects to pick up separately

- **Worker shutdown** · `realtime_agent_bridge.cpp` 91, 159–196, 349–365, 396–405. Registration can race stopping. The completion counter changes outside the condition-variable mutex and the worker touches the bridge after decrementing to zero. Use one synchronized admission and completion protocol with joinable workers or separately owned shared state. Cover thread-start failure and teardown during completion.
- **Suspend behavior** · The schema promises to leave a running task alone, but successful suspension calls cancel-all at 66–74 and 107–111. Align behavior with the advertised distinction between hanging up and stopping work.
- **Cancellation during planning** · `Agent::run` installs the turn cancellation predicate at 1587–1599, after feature preparation at 1425. The planner options lack an explicit cancellation callback at `agent_feature.cpp` 1601–1660. Install cancellation before planning, propagate it into the client and test stopping during a delayed planner response.
- **Stale screen** · `pm_android_agent.cpp` 415–417 falls back to a process-wide screen string (`agent_context.cpp` 1582–1613). Define absent versus cleared input, key any reuse to the right profile and surface, and expire it. Verify why the screen setter uses the location normalizer.

## 6. Verification and merge criteria

### What was reproduced

Isolated C++20 fixtures compiled the supplied history branch, recent-turn renderers, token gate, overlap filter and recall formatting path. The harness supplied minimal JSON accessors, ASCII clipping, a missing-log stub and deterministic candidate order. These checks cover message construction and packing. They do not measure BM25 quality, provider behavior or device latency.

| Input | Current result |
| --- | --- |
| One stored pair and an empty array, then the same pair with a non-array seed | Two messages versus four. The empty-array recent block contained only the turn ID beneath its heading. |
| Client seed with 100,000 bytes, and a separate two-part text probe | The branch retained all 100,000 bytes. It joined “two” and “words” as “twowords”. |
| Identical new request, or a summary-only row with native history on | No previous dialogue. The summary also disappeared from the compact block. |
| New pair of 35 + 4,000 bytes followed in budget order by a 1,960-byte older reply | The oldest emitted dialogue message was an orphan assistant reply. |
| Five synthetic 400-byte recall lines | Telemetry counted five. Three rows fit in 1,324 bytes. |
| A 1,600-byte first line followed by a short line | The formatter returned a 91-byte heading and zero rows. |
| Rich formatting with the same five lines | 2,146 bytes were packed and then clipped to 1,500. |
| Matching probes | “page” matched “homepage”, “publish” matched “published”, and “CNC” missed “CNC spindle”. |

### Run in the full repository

Use the twelve synthetic cases in `Tanit-Context-Cases.json` as test inputs. Load each `turn`, apply the stated policy and any profile or extra feature bits, and stub the store, planner, log loader and weather service. The policy fields and `source_annotations` specify test assumptions for the repository’s test runner.

- Capture the planner input and first executor `wire_messages` at the loopback boundary (`agent_factory.cpp` 1698–1731). Compare the non-system dialogue to `expect.executor_dialogue`, verify `planner_contains` and search both rendered inputs for `absent_from_both` strings. Check the actual provider serializer separately. The saved transcript is assembled before optional reduction.
- Replay Barcelona with the wrong model goal, a late final transcript and a source-only clarification. Assert zero publish calls. Repeat with explicit publication requested and permitted to verify the positive path. Switch to typed Dresden, then reverse the modalities.
- Round-trip a voice log and an allowed payload. Simulate a missing log, denied payload and failed log write. Verify no second action, false success claim or cross-session body access.
- Exercise off, lexical, shadow and hybrid with and without dense support. Test a valid sixth candidate, an oversized first row, multibyte text, a snapshot collision, an empty schema set and a planner rejection. Assert packed IDs match the final prompt.
- Record history source, covered exchange IDs, dropped-row reasons, per-section bytes, planner fallback, actual tool names, calls before first useful lookup, rounds and input tokens. Use synthetic text in snapshots and omit raw content from routine telemetry.

**Evidence boundary.** Line numbers refer to the seven submitted source files. The C++ files and header are under `packages/llm.cpp/src/llm/`, except for `src/android/pm_android_agent.cpp`. The original incident note supplies the phone results, the default seed declaration, Android callback and prompt details, provider mapping and Kotlin symptom. The referenced logs and those additional implementation files were not included. Verify them in the repository before closing the incident. No production files were changed.
