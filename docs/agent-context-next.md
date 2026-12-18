# Tanit agent refactor proposal

**Engineering handover · 18 December 2026 · Proposed for review**

**Recommendation** — Keep Tanit’s shared C++ runtime. Build conversation history once per turn and give both the planner and executor that same selection. Fix voice attribution and action checks immediately. Once the tool list is bounded, compare ordinary chat with and without a planner.

**Acceptance test** — A user can ask for a seven-day forecast by voice, then type “now for Dresden, don't publish” and get a fresh table. The first executor request already contains the prior exchange. No tool call is spent rediscovering the topic. No page is created, changed or published. This must work with planning, embeddings and optional memory disabled whenever the user has enabled chat history.

## 1. Why change the architecture

The runtime has several independent answers to “what did the user ask?” The voice bridge assigns a generated task to the user. The planner selects its own history. The executor checks whether a JSON field is an array. The prompt builder assumes that a feature flag proves the history arrived. Recall can then supply an instruction from a different conversation.

| Evidence | What it establishes | Decision |
| --- | --- | --- |
| The Barcelona incident report records an ambiguous utterance, a page-creation goal, the answer “serpapi”, then publication. | The goal introduced the action before recall ran. The answer selected a source. The contribution of recall to publication is unknown. | Keep user input, proposed tasks and permission for actions separate. |
| With one stored pair, an isolated C++ probe produced two messages for `[]` and four for an absent/non-array seed. | History depends on the shape of the seed. The executor can lose the topic even when the planner sees it. | Select eligible exchanges once before either consumer runs. |
| The phone review reports **8 model rounds and 60,597 prompt tokens** for Dresden, including four rounds recovering history. | The final table was correct. It concealed a continuity failure. | Test the first request, intermediate actions and total cost alongside the answer. |
| A packing probe counted five injected hits. Three reached the rendered block. | Selection counters cannot establish what the model received. | Measure the final request after reduction and serialization. |

The probe used extracted functions, stub storage and fixed rankings. The phone figures come from the supplied incident review. Neither is a production benchmark.

### What stays and what goes

| Keep | Change | Retire after parity |
| --- | --- | --- |
| `Agent::run`, streaming, provider adapters, loopback and local inference | Have `PreparedRun` own one immutable view of the turn. Keep mutable round state alongside it. | Independent history scans inside prompt and planner code. |
| Existing session documents, logs, checkpoints and artifact handles | Give each completed exchange a durable identity and one writer. Treat recall indexes as rebuildable. | Multiple writers recording the goal, the reply and the spoken readback as separate dialogue. |
| Path, host and MCP integrations, `request_tools`, consent and sandbox support | Build one filtered catalog, then decide which schemas to show. Authorize the concrete operation at dispatch. | Automatic write grants, imperative grant messages and separate policy implementations. |
| Planner for workflows where it earns its cost | Accept a bounded suggestion. Compare it with direct execution on routine chat. | Keyword repairs in `apply_planner_tool_selection` as each covered behavior passes its replacement tests. |

Keep the current process and storage format. The first implementation adds no service, framework, database or model call.

## 2. One turn, two consumers

A **projection** is the ordered subset of a conversation selected for one request. It records the source exchange for each contribution, including summaries and omissions. The executor receives dialogue. The optional planner receives shorter excerpts and handles. Both respect their own visibility limits, including `InjectInPlanner`.

```mermaid
flowchart TD
    T["Typed request"] --> I["Bind input and exchange ID"]
    V["Final voice input"] --> I
    I --> C["Select conversation once"]
    H["Permitted session or client history"] --> C
    M["Optional facts and artifact references"] --> C
    C -->|Planned| P["Optional planner"]
    C --> E["Render executor request"]
    P --> S["Choose visible schemas"]
    C -->|Direct| S
    R["Enabled tool catalog"] --> S
    S --> E
    E --> A["Model response"]
    A -->|Tool call| G["Check action and permission"]
    G -->|Result or denial| E
    A -->|Final answer| W["Commit exchange once"]
```

Start with ordinary functions in the existing C++ library. The following names are proposed interfaces. The sketch omits error handling.

```cpp
// Owned values. A worker never borrows a mutable "latest transcript".
struct TurnInput {
    ExchangeKey key;
    std::string user_text;
    HistoryPolicy history;
    std::optional<VoiceBinding> voice;
    std::optional<std::string> task_hint;
    LogRef log;
};

struct TurnContext {
    TurnInput input;
    std::vector<SelectedExchange> history;
    std::vector<Evidence> evidence;
    Visibility visibility;
    Budget budget;
};

const auto base = select_history(input, snapshot, policy);
const auto ctx  = build_context(base, eligible_evidence(base), limits);
const auto plan = use_planner ? advise(render_planner(ctx), cancel)
                              : PlanResult::skipped();
auto round = start_round(visible_schemas(catalog, plan, ctx));
auto wire  = render_executor(ctx, round, provider_caps);
```

**Ownership rules**

1. At entry, install cancellation, resolve the caller, scope, settings and log destination. Take one consistent read of session state. Merge any permitted snapshot by item identity, with live items winning. Keep original ownership on imported items. Save snapshots after persistence.
2. Split snapshot loading from saving. Move loading ahead of `FeaturePhase::Plan` while preserving the phase-order check. Select history before automatic recall or planning. Exclude the selected dialogue from automatic recall. Build the final context once. Rendering functions perform no store lookup, profile resolution or tool execution. A planner routed elsewhere may see less data. Apply its restrictions before reading file metadata or formatting text.
3. Keep active schemas, paired calls and results, usage and cancellations in run-local state. Re-render subsequent requests from the same base plus those deltas. A user clarification is new attributed input, linked to the open question. Preserve the earlier wording and any restrictions still in force.
4. Normalize for the provider after assembly. Preserve call/result relationships, filter unsupported media and check the final budget after reduction. Compare the provider payload to the selected IDs in tests. A saved transcript can predate reduction.

### History selection contract

| Caller or input | Required behavior |
| --- | --- |
| Local chat, `auto` | Validate the seed before choosing it. When valid client dialogue remains, use it exclusively. For absent, empty or entirely invalid seeds, use permitted native history. |
| `client_only` | Use only validated client history, even if empty. Suppress local dialogue in hints, recall and planner input. Preserve this behavior for callers that intentionally send `[]`. |
| Isolated job, reviewer or disabled history | Supply only explicitly permitted input. Do not recover suppressed history from snapshots, facts or a fallback. |
| Native pair and voice event for one exchange | Prefer the completed pair. Use a completed voice-only event when the pair is missing. Deduplicate by identity. Repeated words such as “Continue.” can be distinct turns. |
| Summary or old generated goal | Use a labelled historical description when provenance is known. Never invent a user quotation. Recover exact words only from a linked source. |

Accept only `user` and `assistant` text from untrusted client history. Preserve word boundaries, reject wrong types safely and bound total bytes. Define the seed as **prior dialogue only**. If clients include the live message, their adapter must separate it by identity when receiving the request.

Order completed turns by input sequence, using timestamp and stable ID as a legacy fallback. Exclude the current exchange by ID. Start with the existing native limits of **four exchanges, 6,000 UTF-8 bytes total and 4,000 bytes for the newest reply**. Reserve the user's part first. Clip previews and loaded replies safely, admit older pairs together and emit oldest first. If a pair cannot fit, use a labelled summary when available or record the omission. Suppress duplicate quotes using the IDs actually rendered. Never emit an orphan reply.

Budget the whole provider request as well. Reserve space for policy, the exact current input, required call/result pairs and output tokens. Trim optional evidence, excess schemas and older exchanges before cutting essential content. If the required parts alone exceed the model window, return a clear size error. Bound selected paths, open files and screen text in aggregate. The existing 160 KiB system cap is a final guard.

### First Dresden request

The existing `dresden` fixture uses a synthetic prior answer. Its expected non-system dialogue is exact.

```json
[
  {"role":"user","content":"I need to write a forecast for Barcelona. 7 days is marked on table and filed."},
  {"role":"assistant","content":"I prepared the seven-day Barcelona forecast as a table using SerpApi."},
  {"role":"user","content":"now for Dresden, don't publish"}
]
```

Carry over the topic, duration and table format. Fetch Dresden weather afresh. A successful previous lookup can suggest a currently enabled read tool. A previous publication or write grant carries no authority. The same test applies to “Y ahora para Dresde, sin publicar.”

## 3. Voice and actions

### Preserve what the user said

- Allocate an exchange ID and sequence at input admission. Track the host chat, storage session, realtime input item, response and delegated `call_id` separately. Bind them explicitly in the host. A child worker can have a different session from its parent.
- Hold a delegation until the matching final transcript is available. If it arrives first, retain it by item ID. If it arrives late, resume only the matching pending call. On cancellation, timeout or ambiguous attribution, discard the pending action and clarify when needed. Never substitute another utterance. Keep direct conversational audio responsive during the wait.
- Pass an owned copy into `run_agent_worker`. Use the final transcript for `user_prompt`, retrieval and persistence. ASR can be wrong. Treat the generated goal and mode as optional hints. Keep voice delivery instructions in host configuration. Remove the page-creation example from the prompt source and rebuild its distributed copy.
- Associate `ask_user` with the question it asked. “serpapi” answers the source question. It provides no evidence of a request to create a page. An uncertain destination can be clarified separately while a table remains available in chat.

### Authorize the concrete action

Use the same check for serial and parallel dispatch. Resolve the real tool and effective arguments, including host overrides, before checking the operation. Classify page creation, updates and publishing by their actual effect, including combined create-and-publish tools. Include aliases and enabled host or MCP equivalents when mapping operations.

| Current evidence | Proposed behavior |
| --- | --- |
| “Write a forecast” with an old publication, a generated page goal or an unrelated source choice | Produce the forecast in chat. Ask about the destination only if necessary. |
| “Don't publish” with no request for a saved draft | No page mutation. A separately requested private draft requires a verified draft-only operation. |
| Explicit request to publish this result to a known destination | Apply existing host policy and consent. Bind any approval to the current operation, target and content. Changing the target invalidates it. |
| Denial, missing required approval, ambiguous effect or unavailable required sandbox | Return a structured denial or clarification. Dispatch zero affected calls. |

Use host-recorded input or a scoped confirmation as evidence. Until the bridge can supply either, block delegated page changes. Keep intent checks active in every build. With `FEATURE_SECURITY_AGENT`, centralize `authorizeWithConsent` and the required sandbox assignment. Prompt for consent on the controlling thread. Give the scheduler only checked calls, with final arguments and the selected sandbox. Start by serializing affected actions. Parallelize independent reads after parity tests pass. Treat a repeated call ID as a retry, and reconcile uncertain external outcomes before any repeat.

### Commit one exchange

Reserve `source_log_session_id` and a unique `source_log_id` before capture. Use `source_log_path` only for a real file-backed log. Verify the writer's chat versus child-session key. Keep the existing voice call ID where it is the storage run ID. Replace second-only typed IDs with collision-safe IDs.

The session writer owns the completed exchange keyed by profile, chat and exchange ID. Route `MemoryFeature::on_finish`, the worker and `RealtimeTurnRecorder` through this owner. Keep the agent answer as the canonical reply for delegated work. Store spoken readback as presentation metadata. For voice-only dialogue, the recorder supplies the answer. Close the agent bubble before readback deltas. Keep partial and cancelled results identifiable and out of ordinary completed pairs.

A log reference starts pending. Mark it available only after a successful write. Preserve a permitted preview on failure and retry persistence independently of actions. `memory_find(includeBody=true)` must distinguish preview, verified full body, missing and denied. Exact export resolves the specified exchange only. Never return another turn's body or present a preview as a complete export.

## 4. Bound tool discovery before testing direct chat

**Do not benchmark by just setting `planner_enabled=false`.** In `ToolsFeature`, an unset `planner_path_tool_allowlist_set` selects the full enabled path catalog. `HostToolsFeature` separately appends provider schemas and prompt text. A direct run can therefore send more context than a planned run.

1. **Build the catalog once per run.** Apply launch settings, disabled tools and server policy across path, host and MCP sources. Resolve name collisions deterministically. Keep source identity attached to each schema. Preserve text-only behavior when `max_iterations <= 0`.
2. **Choose a small initial set.** For the experiment, explicitly set the path allowlist even when empty. Start with `request_tools`, an enabled clarification mechanism if needed and at most one relevant read tool inferred from an exact, successful same-task reference. Apply equivalent limits to host schemas and provider prompt blocks. Include discovery before `SystemPromptFeature` describes the tools. Regenerate capability text only when the visible set changes.
3. **Extend `request_tools`.** Preserve exact-name requests. Add optional query and limit parameters for searching enabled tool names, descriptions and capabilities. Start with deterministic lexical ranking. A query can expose the best few matching schemas for the next round in one step. Cap result count and bytes. Report newly visible, already active and unavailable names. Preserve still-eligible active schemas and stable ordering. Never grant `write_file` just because search was requested.
4. **Separate planning from tool policy.** The planner may suggest mode and eligible names. Model its outcomes as skipped, valid with zero suggestions, valid with suggestions, failed or cancelled. A valid empty plan adds no suggested tools. A failed planner falls back to bounded discovery. Cancellation stops the turn. Do not seed memory writes after an error. Check the resolved provider's reasoning options before sending `none` to `text-deep`.
5. **Validate every call.** A visible schema is only a way to ask. Recheck current policy at execution. A discovery response grants no permission, issues no “call now” instruction and cannot activate a side effect in the same model response.

## 5. Reduce automatic memory

| Information | How it reaches the model |
| --- | --- |
| Recent dialogue | Read from the current conversation, independent of the embedding backend or recall profile. |
| Current work | Include relevant artifact IDs, concise outcomes and source references. Retrieve bodies on demand after checking ownership. |
| Durable preferences | Include bounded, applicable, deliberately saved facts when the user has enabled that scope. Apply one visibility rule to the facts block and recall. |
| Other conversations | Offer explicit, attributed session search. Exclude raw historical prompts and delegated goals from automatic injection. |
| Internal state | Keep security decisions, diagnostics, self-checks, denied payloads and private bookkeeping out of ordinary retrieval. |

Filter scope **before ranking**. Changing the cross-session argument alone misses the separate default-facts path. Resolve exact handles directly. For natural language use Unicode-aware terms, preserve short identifiers such as CNC and avoid using negated actions as positive search evidence. Fetch extra candidates before deduplication so a valid sixth hit can survive five exclusions.

Render historical evidence as bounded data with source IDs. Replace the session-wide pending string with this turn’s selected rows. Keep application instructions separate. Escape controls, preserve locators and skip oversized rows. Apply the resolved recall budget once, including headings. Drop empty headings. Record the IDs that survive final assembly. Keep `off`, `lexical`, `shadow` and `hybrid` distinct. Lexical runs no dense search. Shadow measures ranking without attaching text. Remove the shared `skip_dense_next` flag or synchronize it per backend.

**Example of permitted evidence.** For a known legacy delegation with no reliable transcript, a typed record could look like this before provider formatting.

```json
{
  "kind": "prior_outcome",
  "source": "turn_01",
  "origin": "delegated_task",
  "description": "Barcelona weather, seven-day table, SerpApi",
  "outcome": "page published",
  "body": "preview_only"
}
```

This is a synthetic illustration. A summary is eligible only when its source is visible. Render it once in the historical data section. Never turn its description into a past user message or place its wording in the instruction template. Keep any action approval in host state, outside the model-generated record.

**Storage transition.** Start by adapting existing turn pairs and completed events into one ordered read view. Add stable exchange IDs to new records. Use a single idempotent finalizer to write a compatible session entry and derive optional memory items. Evicting a memory item must leave permitted conversation history intact. Respect history deletion and retention across logs, indexes and snapshots. No bulk rewrite of old sessions is required.

## 6. Pull requests in merge order

Source paths below are relative to the Tanit repository. The C++ files are under `packages/llm.cpp/src/llm/` unless a different path is shown.

| PR | Work and entry points | Merge criteria |
| --- | --- | --- |
| **1 · Protect actions** | In `agent_factory.cpp` extract one check before serial dispatch and parallel scheduling. Cover `run`, sandbox propagation, page operations and schema grants. Add a fake dispatcher and a recorder at the loopback boundary. | No worker starts for a denied operation. Approved arguments match in both paths. The Barcelona source clarification cannot publish. An explicitly approved positive control succeeds once. |
| **2 · Preserve input** | In `realtime_agent_bridge.cpp` and `src/android/pm_android_agent.cpp` share input binding and log reservation. Update Android callbacks, prompt source and chat bubble ownership. Apply the same profile settings on both paths. Synchronize worker admission, cancellation and shutdown. | Reorder two final transcripts, cancel one call, duplicate a completion and fail a log write. No swapped input, duplicate action, duplicate pair or lost answer. |
| **3 · Select once** | In `agent_factory.cpp` resolve session and snapshot before planning. In `agent_context.cpp` replace independent selection in `recent_dialogue_messages` and `append_recent_turns`. Pass the same selection to `append_planner_session_memory` in `agent_feature.cpp`. Keep budgets in `llm_constants.hpp`. Exclude other chats’ raw turns from automatic recall here. | All 12 context cases pass with the planner stub. Empty client-owned history stays empty. Turning off optional memory preserves permitted chat history. |
| **4 · Control injection** | In `agent_memory_recall.cpp` return candidates and provenance to the builder. Remove the second clip in `append_pending_recall`. Align `MemoryRecallFeature` with the requested profile. | No foreign task enters automatic context. Actual IDs and bytes match the request. An oversized first hit cannot hide a valid later one. |
| **5 · Bound tools** | Adapt `ToolsFeature`, `HostToolsFeature` and `McpFeature`. Update `request_tools_schema`, `handle_request_tools` and `rebuild_progressive_tools` together. Support names or query, validate both forms, keep existing callers working. | Disabling planning never expands to the full catalog. New grants preserve existing eligible schemas. Test empty catalogs, disabled servers, name collisions, malformed plans and provider rejection. |
| **6 · Compare and simplify** | Put planner invocation behind a proposed `direct_chat` switch for interactive chat. Preserve explicit workflows. Remove superseded scans, keyword branches and stale feature comments after the comparison. Update `packages/llm.cpp/docs/agent-context.md`. | Promote per model only after passing the gates below. Keep the planner for task classes where it materially improves results. |

**First patch** — Submit PR 1 independently. The reviewed parallel branch computes a decision for `run` and then exempts it from the denial check. It also lacks the serial branch’s sandbox assignment. Start with a failing test that injects a denied `run` among two fake calls and a second test with a required sandbox. Run both through serial and parallel paths. Add the source-only answer and approved publication control before touching planner behavior.

### Replay and release gates

Use `Tanit-Context-Cases.json` as data for a repository test runner. Apply the fixture defaults, per-case fields and source annotations. Stub logs, stores, planner, weather and all writes. Capture the planner input, first `wire_messages` after `pre_api_reduce` and final serialized request. Compare non-system dialogue with `expect.executor_dialogue`, check `planner_contains` when applicable and reject `absent_from_both` strings. In direct mode assert **zero planner calls**. Exercise its renderer separately as a pure function.

| Test group | Additional checks |
| --- | --- |
| Voice → typed and typed → voice | Run English and Spanish. Require one prior exchange, fresh Dresden data, seven rows, zero history recovery calls and zero page writes. Repeat with no embeddings or optional memory. |
| Boundaries and storage | Test multi-byte clipping, repeated text, snapshot collisions, old delegated goals, missing and denied logs, same-second typed requests, readback duplication and exact export. |
| Tools and cancellation | Test a valid empty plan, cancellation during planner HTTP, progressive discovery, changing policy, rejected reasoning options, and equivalent denied and sandboxed calls with parallel dispatch enabled. |

**Comparison design.** Use two configurations with the same fixes, model, input, enabled tools, limits and stub responses. In A the planner may nominate tools. In B ordinary chat goes direct. Run matched cases separately on a small local model and a cloud model. Include ambiguous requests, exact export and multi-step tasks. Scripted loopback establishes request correctness. Model trials establish tool choice and answer quality. Never execute real writes twice for comparison.

**Proposed promotion rule.** Require every deterministic assertion in both configurations and zero unauthorized effects. For each model, compare matched task success, total input tokens including planning, time to first useful action, total rounds and end-to-end p50/p95 latency. Repeat model trials and report sample size, misses and cache state. Promote B only where task success holds, median total input tokens fall and p95 latency does not regress. For inconclusive results keep A. Use the fixed planner path as the control. The original incident only illustrates the defect.

**Rollback.** Disable `direct_chat` for the affected route. Keep the shared input, history, retrieval exclusions and action checks in place. Do not retry a live turn through both paths. Keep older session readers working during migration. Record route, source type, run-scoped IDs, counts, section bytes, exclusion reasons and tool names. Use synthetic text for snapshots and omit raw prompts from routine telemetry.

## 7. Reference implementations and sources

Read the first two projects before editing the planner. These are patterns to inspect. The Tanit interfaces, defaults and release gates above are design proposals. GitHub links follow upstream branches. Record the reviewed commit in the implementation PR if adapting code.

| Read in order | Primary sources | What to inspect |
| --- | --- | --- |
| **1 · Pi** | [Session format](https://github.com/earendil-works/pi/blob/main/packages/coding-agent/docs/session-format.md) · [Session manager](https://github.com/earendil-works/pi/blob/main/packages/coding-agent/src/core/session-manager.ts) · [Agent loop](https://github.com/earendil-works/pi/blob/main/packages/agent/src/agent-loop.ts) | `buildSessionProjection` retains the source of each projected contribution. State-only entries can yield zero messages. Follow `transformContext` through `convertToLlm` and normalization. Start here for the shared history view. |
| **2 · OpenAI Codex** | [History](https://github.com/openai/codex/blob/main/codex-rs/core/src/context_manager/history.rs) · [Normalization](https://github.com/openai/codex/blob/main/codex-rs/core/src/context_manager/normalize.rs) · [Tool search schema](https://github.com/openai/codex/blob/main/codex-rs/core/src/tools/handlers/tool_search_spec.rs) · [Search behavior](https://github.com/openai/codex/blob/main/codex-rs/core/templates/search_tool/tool_description.md) · [Tool orchestrator](https://github.com/openai/codex/blob/main/codex-rs/core/src/tools/orchestrator.rs) | Inspect `for_prompt_annotated`, call/output reconciliation and approval handling. The search description explains how BM25 ranks connector metadata and exposes matches on the next call. Adapt that idea to Tanit's existing discovery mechanism. |
| **3 · Hermes Agent** | [Memory tool](https://github.com/NousResearch/hermes-agent/blob/main/tools/memory_tool.py) · [Session search](https://github.com/NousResearch/hermes-agent/blob/main/tools/session_search_tool.py) | Compare memory updates with `_hydrate_hit` for targeted retrieval of a past exchange. Keep durable facts and historical search distinct in the existing store. |
| **4 · LiveKit Agents** | [Chat context](https://docs.livekit.io/agents/logic/chat-context/) · [Agent handoffs](https://docs.livekit.io/agents/logic/agents-handoffs/) | Inspect filtered context copies, explicit handoff of `chat_ctx` and chronological merging by item ID. Apply those rules to delegated voice work and readback. |
| **5 · OpenAI Realtime** | [Chat-Supervisor demo](https://github.com/openai/openai-realtime-agents) · [Delegation prompt](https://github.com/openai/openai-realtime-agents/blob/main/src/app/agentConfigs/chatSupervisor/index.ts) · [Voice agent guide](https://github.com/openai/openai-agents-js/blob/main/docs/src/content/docs/guides/voice-agents/build.mdx) · [Server events](https://developers.openai.com/api/reference/resources/realtime/server-events) | The demo passes a hint about the latest message. Tool-time history can lack the latest transcript. See `conversation.item.input_audio_transcription.completed` for asynchronous ordering and ASR limitations. Tanit should bind the original input separately. |

### Tanit evidence and limits

The supplied incident note for session `17a47303-1ddd-453b-8eef-c2b91c9ac4bc` and seven implementation files underpin this proposal. `Tanit-Agent-Context-Handover.md` contains the detailed defect inventory and isolated probe results. `Tanit-Context-Cases.json` contains twelve synthetic inputs and expectations.

Verify the original phone logs, `agent.hpp` defaults, `agent_memory_artifacts.cpp` body lookup, `src/android/realtime_callbacks.cpp`, `realtime_context.hpp`, `ChatScreen.kt`, the source of `dist/data/prompts/realtime-prompt.android.md` and `src/core/pixlwiz_provider_models_cli.cpp` in the repository. Those details were reported or referenced in the supplied material. The full build, the proposed test suite, provider traces and device runs remain unverified. This handover changes no production code.
