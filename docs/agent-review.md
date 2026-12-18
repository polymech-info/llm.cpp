# Agent review — session `17a47303-1ddd-453b-8eef-c2b91c9ac4bc`

Handover from the Barcelona / Dresden voice session on 2026-12-18.
The phone chat shows one thread. The model did not see that thread.

Evidence (pulled off the phone, already in the repo):

| What | File |
| --- | --- |
| What the user said, and what the bubble shows | `android/sessions/sessions/17a47303-1ddd-453b-8eef-c2b91c9ac4bc.transcript.json` |
| Session store after both turns | `android/sessions/sessions/resources/documents/session-memory__17a47303-1ddd-453b-8eef-c2b91c9ac4bc.doc` |
| Voice turn (Barcelona), agent id `call_RGHkvievT52FKNb1` | `android/sessions/sessions/resources/documents/session-log__17a47303-1ddd-453b-8eef-c2b91c9ac4bc__call_RGHkvievT52FKNb1.doc` |
| Typed follow-up (Dresden) | `android/sessions/sessions/resources/documents/session-log__17a47303-1ddd-453b-8eef-c2b91c9ac4bc__agent-17a47303-1ddd-453b-8eef-c2b91c9ac4bc-20261218-155506.doc` |

Phone logcat for a live repro is in `android/docs/android-debugging.md`. That doc is the VFS / pair path. It does not explain this prompt bug.

## What the user said

Spoken, stored as the user bubble:

> I need to write a forecast for Barcelona. 7 days is marked on table and filed.

The text agent never received that sentence. `run_pm_agent` was called with:

> Create a Tanit page titled “Weather forecast for Barcelona — next 7 days” using the marked table and file as the source content.

`prepare_turn` then appended the voice marker, so `turn.user_prompt` is that goal plus `[Voice request. …]`. Session memory stored the goal, not the transcript (`mode: realtime_agent`).

The follow-up was typed: `now for Dresden, don't publish`. Dresden was answered as a markdown table and was not published. Barcelona had already been published as a Tanit page.

## Problems

### 1. Past prompts from other chats are injected as the current task

Barcelona recall (`injected_hits: 5`, `injected_bytes: 1450`) wrote this into the system prompt under `## Recalled memory`:

- `ae14ba75-…/turn_2554882370` — user: *Create a Tanit page titled "Barcelona 7-day weather forecast" with a markdown table…* plus the same `[Voice request. …]` marker.
- `session-1a23ddddace-…/turn_5878868919` — user: *Create a Tanit page with a markdown table listing the 9 saved recordings…*
- `session-1a23ddd7d67-…/turn_6128805347` — a library-recordings turn. Two further hits were ranked and dropped by the inject budget.

Dresden recall (`injected_hits: 1`) injected `2e1b5524-…/turn_1717710929`: *What articles or pages did we publish recently?* The only shared token is `publish`, from “don't publish”.

`query_shares_token` returns on the first alphanumeric token of length ≥ 4. The rewritten Barcelona goal starts with `Create`, so every older “Create a Tanit page …” voice goal matches. The block is labeled context, but each line is a previous user prompt, voice marker included, and the top hit is the same task from another session.

The voice rewrite itself happens before this injection. `realtime-prompt.android.md` tells the voice model to name the goal as `Create a Tanit page titled …` and to keep the user’s words. It kept neither. The agent then asked `I don’t see the marked table or file` (`ask_user`). The person answered `serpapi`, and the page was created from SerpApi.

### 2. Same-session history is removed and not put back

`InjectRecentMessages` is on in `k_default_structured_memory_features`. That sets `include_quotes = false` in the executor’s `## Recent turns`, on the assumption those lines become real `user` / `assistant` messages.

They do not. `Turn::seed_chat_messages` defaults to an empty JSON array. `AgentFactory::run` treats any array as client-supplied history and skips `recent_dialogue_messages`. An empty array still takes that branch.

Dresden’s wire is only `system` + `now for Dresden, don't publish`. The executor’s recent-turn block is:

```text
[turn_1174541739]
  info_lookup ok payload_available=false query=ask_user
  request_tools ok payload_available=false
  … 6 more calls
```

The header still says “User and assistant are two lines each.” Both lines are gone. The planner’s copy of the same block still has the quotes (`append_recent_turns` there leaves `include_quotes` at the default). The executor is the call that does the work.

The model spent four rounds recovering the previous request: `info_lookup` → `request_tools memory_find` → `memory_find` with an empty query (`count: 0`) → `memory_find itemId=turn_1174541739 includeBody=true`. That call returned the metadata summary and `body_found: false` / “This item has no retrievable assistant body.”

### 3. Voice runs never stamp `source_log`, so the body cannot be reloaded

Typed Android turns set `turn.source_log_id` and `turn.source_log_path` before `run_turn` (`pm_android_agent.cpp`). The voice worker does not. It writes the log after the turn, with `run_id = call_id` (`call_RGHkvievT52FKNb1`).

`payload_available` is true only when that id or path was set at capture. Every Barcelona tool row is `payload_available=false`, and the turn pair has no `source_log`. `includeBody` reads the log, not `metadata.assistant`, so the 174-character reply already in the item is reported as missing. Dresden’s own turn pair does have `source_log` and `body_available: true`, because that turn was typed chat.

### 4. Planner failed closed on `text-deep`, then seeded the wrong tools

Dresden planner: `reasoning_effort: none`, `fallback: true`, `failure_safety_net: true`, `output_chars: 0`.

```text
litellm.BadRequestError: OpenrouterException - Reasoning is mandatory for this endpoint and cannot be disabled.
model group 'text-deep' … no fallback model group
```

The safety net seeded `info_lookup`, `memory_read`, `memory_write`. Combined with problem 2, the executor’s first action was a memory catalog lookup instead of the weather search. Eight model rounds, 60597 prompt tokens, about $0.075, for a seven-row table. Rounds 3 and 7 also rewrote the prompt cache (`cached_tokens: 0`) when tool schemas changed.

`tanit_planner_reasoning_effort` is what sent `none`. This endpoint rejects that.

### 5. The chat bubble glues the spoken follow-up onto the agent reply

Transcript assistant text for Barcelona:

> I created the Tanit page … from SerpApi.Done. I created the page with a seven-day daily forecast table for Barcelona.

The first sentence is the agent (`agent_text`). `Done. I created…` is the voice model reading the summary back. `AgentText` sets `liveAssistant` to that bubble id. The next `AssistantText` deltas go through `appendVoiceDelta`, which concatenates onto the same string. Session memory kept only the agent sentence.

## Fix order

1. **Stop injecting other sessions’ user prompts as if they were this task.** `query_shares_token` must not pass on `create` / `page` / `publish`. Prefer this session. Drop the voice-marker tail from inject lines. A hit that is itself a prior `run_pm_agent` goal should not outrank the current goal.
2. **Put the last turn back on the wire.** Call `recent_dialogue_messages` when `seed_chat_messages` is empty. Keep quotes in `## Recent turns` until those messages exist. The planner and the executor have to show the same previous user line.
3. **Stamp `source_log` inside `RealtimeAgentBridge::run_agent_worker` before `run_turn`**, the same way `pm_android_agent.cpp` does, and point `memory_find includeBody` at `metadata.assistant` when the log id is empty.
4. **Pass the spoken transcript as the user text.** Store it on the turn pair. Let the voice model add a short goal only as a hint. `realtime-prompt.android.md` should say to forward the user’s words, and the “Create a Tanit page titled …” line should not be a fill-in template.
5. **Planner:** do not send `reasoning_effort=none` to a model group that requires reasoning. Until that is fixed, a planner error should not seed `memory_read` / `memory_write` for a weather follow-up.
6. **Chat:** start a new assistant bubble for voice deltas that follow `agent_text`, or insert a break. `appendVoiceDelta` in `ChatScreen.kt`.

## Files

| File | What to change |
| --- | --- |
| `packages/llm.cpp/src/llm/agent_memory_recall.cpp` | `query_shares_token`, `memory_recall_enqueue_pending`, `memory_recall_format_inject_block`. Cross-session hits and the “injected once” block. |
| `packages/llm.cpp/src/llm/agent_factory.cpp` | Around the `seed_chat_messages.is_array()` branch (~1545). Empty array skips native history. |
| `packages/llm.cpp/src/llm/agent_context.cpp` | `append_recent_turns` (`include_quotes`), `recent_dialogue_messages`, `build_system_prompt_impl` where `InjectRecentMessages` clears quotes. |
| `packages/llm.cpp/src/llm/agent.hpp` | `Turn::seed_chat_messages` default `json::array()`. |
| `packages/llm.cpp/src/llm/llm_constants.hpp` | `InjectRecentMessages` in `k_default_structured_memory_features`. `k_recent_messages_*`, `k_recall_inject_chars`. |
| `packages/llm.cpp/src/llm/agent_feature.cpp` | `append_planner_session_memory` still prints quotes. Planner call sets `reasoning_effort`. |
| `packages/llm.cpp/src/llm/realtime_agent_bridge.cpp` | `run_agent_worker`: goal becomes `user_prompt`, log is written after the turn, `session_append_turn` stores the goal. No `source_log_*`. |
| `src/android/realtime_callbacks.cpp` | `prepare_turn` appends `k_voice_note`. |
| `src/android/realtime_context.hpp` | `k_voice_note` text. |
| `src/android/pm_android_agent.cpp` | Typed path that does set `source_log_*` before the run. Voice should match it. |
| `dist/data/prompts/realtime-prompt.android.md` | Goals section, the `Create a Tanit page titled …` example. Source prompt is the matching file under the prompts tree that this dist copy is built from. |
| `packages/llm.cpp/src/llm/agent_memory_artifacts.cpp` | `payload_available` and `source_log` are omitted when the id is empty. |
| `src/core/pixlwiz_provider_models_cli.cpp` | `tanit_planner_reasoning_effort` → `none` for `text-deep`. |
| `android/tanit/app/src/main/kotlin/com/polymech/pmimage/ui/chat/ChatScreen.kt` | `AgentText` then `appendVoiceDelta` on the same id. |

Background that is still accurate, except it predates `InjectRecentMessages`: `packages/llm.cpp/docs/agent-context.md`. The flag and the empty-seed bug are the part that doc does not describe.
