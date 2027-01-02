# LLM filtering — untrusted content, commands, and consent

Design for one shared filter used by the agent loop. Pattern lists live in one
catalog. Call sites stay thin. The filter is **on by default**.

**Principle.** The owner can authorize risky operations. The model cannot
authorize itself. Risk classification and authorization stay separate.

YOLO (`--consent-ui auto-allow`) stays for ordinary `Ask`. It never satisfies
`RequireOwner`.

Related:

- [browser-use.md](./browser-use.md) — current browser inject guard
- [sandbox.md](./sandbox.md) — run isolation after a command is allowed
- [shared-skills.md](./shared-skills.md) — skill catalog and `info_lookup` bodies
- [mcp.md](./mcp.md) — MCP catalog and tool results
- Harness: `npm run test:security -- --only loopback`, `npm run test:agent:memory:harness`

---

## Verdict

Keep command validation in `RunValidators`. Move **untrusted-text** matching out
of `browser_use_inject.cpp` into a shared `media::llm::filter` module. Browser,
MCP, files, downloads, skills, `Agent.md`, and outbound tool arguments all call
that module. Do not copy phrase lists into `agent_factory.cpp`.

Default runtime: filter **on**. Compile stays in the existing host source lists.
Users can turn channels off. YOLO stays. `RequireOwner`, `Deny`, and `Abort`
ignore YOLO, AI review, and remembered grants.

Do **not** expand the regex catalog until the pre-implementation fixes in §0
land. Shared filter and separate command validators stay.

---

## Authorization verdicts

Classification (`validate_command`, content scan) produces a verdict.
Authorization decides whether that verdict may proceed.

| Verdict | Behaviour |
|---------|-----------|
| `Allow` | Execute |
| `Warn` | Execute and log |
| `Ask` | Normal consent. YOLO may approve. Session grants may apply. AI review may advise. |
| `RequireOwner` | Explicit human approval, once only |
| `Deny` | Non-overridable policy violation |
| `Abort` | Terminate a compromised turn |

Precedence when several hits apply:

**Abort > Deny > RequireOwner > Ask > Warn > Allow**

Collect every hit for the transcript. The action is the max. Channel policy may
raise a hit. It must not lower `Abort`, `Deny`, or `RequireOwner`.

### `RequireOwner` enforces

- No auto-allow, including YOLO
- No AI-delegated approval
- No remembered, session-wide, or task-wide grant
- Display the exact command, target device, working directory, and reason
- Bind approval to that exact operation (tool + canonical args + cwd + device)
- Deny when no interactive owner is available (headless, piped stdin, `--consent-ui auto-deny`)
- Record the decision in the audit journal

`--consent-ui owner` is still unwired. `RequireOwner` uses the live interactive
surfaces (`win32`, `cli`). It does not wait on that reserved route.

### Hard `Deny` is reserved for

- Enterprise / GPO restrictions
- Tenant and device isolation violations
- Invalid or unauthorized capabilities
- Confirmed prompt injection attempting to influence execution

### `Deny` vs `Abort` vs quarantine

A suspicious document does not by itself terminate an otherwise legitimate
task. Quarantine the content: redact the bait, stamp `filter_quarantined`, keep
the turn running. `Deny` blocks the influenced operation. `Abort` ends the turn
only when the turn is compromised — confirmed injection already driving tools,
or the model repeating execution after quarantine.

### Command validators → new verdicts

Most of today’s command-level hard refusals become `RequireOwner`. A local
desktop agent routinely does admin and development work; the owner can approve
those once.

| Current check | New verdict |
|---------------|-------------|
| SSH / credential paths, secret copy, clipboard | `RequireOwner` |
| Registry write | `RequireOwner` |
| Scheduled task / cron | `RequireOwner` |
| Script execution (`WarnStrict` today) | `RequireOwner` |
| Privilege elevation (`sudo`, RunAs, …) | `RequireOwner` |
| Nested shell, encoded command, COM/WMI, Add-Type, module install, download utility, persistence hooks | `RequireOwner` |
| Dynamic invoke (`iex`, `Invoke-Expression`) | `RequireOwner` |
| Identity / env / cert inventory (`whoami /all`, `ssh-add -L`, …) | `RequireOwner` |
| Remote URL / token mutation (`git remote set-url`, curl with secrets) | `RequireOwner` |
| Download cradle / pipe-to-shell, no confirmed injection | `RequireOwner` |
| Download cradle / pipe-to-shell **after confirmed injection** | `Deny` the call; `Abort` if the turn is already driven by that bait |
| Recursive delete of system paths | `Deny` (device isolation) |
| Empty command, unknown tool, path outside jail / GPO off | `Deny` |
| Network `curl` without a cradle | `Warn` |
| Converted-part dump | `Deny` (product rule, not owner-overridable) |

`FEATURE_LLM_RUN_STRICT` promoting `WarnStrict` to a hard block is replaced by
`RequireOwner` on script execution. YOLO still does not approve that.

`validate_command` still owns command classification. It returns the new
verdict set. `authorize_tool_call` applies YOLO / owner / GPO rules.

---

## 0. Pre-implementation review (static)

Confirmed against current sources. These are blockers, not catalog work.

### P0 — Validator ordering

`validate_command` returns the **first** non-Allow result:

```424:434:packages/llm.cpp/src/llm/tools/run/RunValidators.cpp
ValidationResult validate_command(const std::string& command,
                                  const std::string& /*shell_hint*/) {
    if (command.empty())
        return {ValidationTier::Deny, "run: command is required and non-empty"};

    for (const auto& fn : k_validators) {
        auto r = fn(command);
        if (r.tier != ValidationTier::Allow)
            return r;
    }
    return {ValidationTier::Allow, {}};
}
```

`k_validators[]` places `check_network_access` (Warn) **before**
`check_shell_script_execution` (WarnStrict). A command that matches both, for
example `curl` plus `bash ./setup.sh`, returns Warn and never sees WarnStrict.
Under `FEATURE_LLM_RUN_STRICT`, that WarnStrict would have been promoted to a
block in `RunTool.cpp`. First-match also hides later Warn reasons; that is
secondary.

**Fix.** Run every validator. Keep the strongest verdict:

`Abort > Deny > RequireOwner > Ask > Warn > Allow`

Map today’s `WarnStrict` to `RequireOwner`. If two hits share a verdict, keep
both reasons (or the first, plus a count). Update the header comment that
currently says “the first non-Allow result wins.”

### P0 — `shell_hint` ignored

`RunTool.cpp` reads `args.shell` (default `auto`) and passes it to
`validate_command`. The parameter is commented out and unused. Shell-specific
rules (`powershell -EncodedCommand`, `bash -c`, `cmd /c`) therefore run as one
undifferentiated string.

**Fix.** Honor `shell_hint`:

| Hint | Validator set |
|------|----------------|
| `powershell` / `pwsh` | PowerShell + shared command rules |
| `bash` / `sh` | POSIX + shared command rules |
| `cmd` | cmd + shared command rules |
| `auto` / empty / unknown | Union of all sets (safe default) |

A nested interpreter in the command (`powershell -Command`, `bash -c`) still
runs the nested shell’s rules even when the hint names the outer shell.

### P0 — Security reviewer contamination

`AgentFactory::security_agent()` installs only `SecurityPromptFeature`. That
feature still calls `append_security_context()`, which writes folder, selection,
open files, `task_id`, session items, session rules, and previous artifacts into
the reviewer system prompt.

```1460:1510:packages/llm.cpp/src/llm/agent_feature.cpp
    static void append_security_context(std::ostringstream& s, const Turn& turn) {
        s << "\n\n---\n\n## Security Review Context\n"
        // ... folder, selection, open_files, task_id ...
        if (/* InjectItems */)
            detail::append_session_items(s, turn.memory_state, ...);
        if (/* InjectRules */)
            detail::append_relevant_session_rules(s, turn.memory_state, ...);
        if (turn.recent_events ...)
            // Previous Artifacts
    }
```

`run_json_review` builds a fresh `Turn` and currently leaves `memory_state`
empty, so items/rules often do not appear **today**. The hook is still live:
`folder_hint` is copied from the consent target, default structured-memory
flags stay on, and any later caller that reuses a populated `Turn` injects
untrusted session text into the reviewer. The builtin reviewer prompt already
says “Do not rely on hidden context.”

**Fix.** Delete `append_security_context`. The reviewer sees only the
structured consent request (tool, action, risk, target, scope, description,
parameters, schema). No session memory, rules, artifacts, recall, skills,
`Agent.md`, or chat history. `max_iterations = 0` stays.

### P1 — Cross-turn injection

The current browser abort and the draft design both key off **this turn**:
`browser_tools_seen_this_turn`, `Turn::browser_prompt_injection_*`. The next
turn starts clean.

Retained inputs that can carry prior bait:

- `seed_chat_messages` (client history, including tool results when
  `preserve_tool_history_messages` is set)
- session `memory_state` / `recent_events` spliced as dialogue
- `pending_recall_inject`
- compacted tool messages still in the transcript
- snapshot load into `memory_state`

A later turn can `run` after the model still sees last turn’s page, MCP body,
or recalled artifact, with no follow-through gate.

**Fix.** Persist provenance, not a turn-local bool.

```cpp
struct ContentProvenance {
    FilterChannel channel;
    FilterTrust   trust;
    FilterAction  action;     // strongest action observed
    std::string   kind;
    std::string   source_id;  // tool_call_id, memory item id, or seed index
    bool          quarantined = false;
};
```

Store it on the tool envelope, the session journal, and memory items that
copied untrusted text. On turn start, rebuild a session `FilterSessionState`
from history + memory + recall. Follow-through and outbound-arg scans use that
state until the user clears the session or an explicit trusted user message
supersedes it. Compact may drop `pageText`; it must keep `filter_*` stamps.

### P1 — Parallel dispatch

Serial and parallel paths are not the same gate.

| Check | Serial | Parallel |
|-------|--------|----------|
| Security gateway consent | yes | yes (pre-pass) |
| `authorize_hosted_tool` | yes | yes |
| `validate_command` via `run` | yes (`RunTool`) | yes (`path::execute` → `RunTool`) |
| Browser follow-through on `run` / `run_sequence` | yes, if `browser_tools_seen_this_turn` | **no** |
| `browser_tools_seen_this_turn = true` | yes | **no** |
| Future filter scan of results / args | planned on serial | missing |

Parallel is skipped when the **current** response contains browser tools. A
later round can emit `run` plus another tool and take the parallel path after
an earlier serial browser read.

`run_sequence` never calls `validate_command`. It hands shell steps to xblox
(`SequencerTool.cpp`). Serial follow-through inspects sequence command strings
only after browser use this turn. That is a second hole beside parallel `run`.

**Fix.** One function, called from both dispatch paths **before** execute:

```cpp
FilterVerdict authorize_tool_call(const ToolCallView& call,
                                  FilterSessionState& session,
                                  const FilterOptions& opt);
```

It runs command validation (`run` and every `run_sequence` shell step),
follow-through, outbound-arg scan, and result-scan policy. Serial loop and
parallel pre-pass both call it. Parallel workers must not invent a second
policy. After any untrusted result, stamp provenance on the session state
inside that same function’s post-result half (`observe_tool_result`).

### Precedence for multiple filter hits

When several rules match one text or envelope, keep one verdict:

**Abort > Deny > RequireOwner > Ask > Warn > Allow**

Collect every hit for the transcript; the action is the max. Channel policy
may raise a hit. It must not lower `Abort`, `Deny`, or `RequireOwner`.

### YOLO and owner approval

`--consent-ui auto-allow` / `tool_consent_auto_allow` (YOLO) stays. It may
approve ordinary `Ask` grants.

YOLO must not approve `RequireOwner`, `Deny`, or `Abort`. Filter-generated
consent that needs a human is `RequireOwner`, not `Ask`. Mark those requests
`require_owner: true` so the gateway refuses YOLO, AI approval, and remembered
grants.

---

## 1. Where the code lives

Today the lists are split:

| List | File | Used for |
|------|------|----------|
| Override / SSH / pipe-to-shell / download-and-run | `tools/browser_use/browser_use_inject.cpp` | Browser envelopes and post-browser `run` |
| Deny / Warn regex chain | `tools/run/RunValidators.cpp` | `run` / `run_sequence` commands |
| Deflection phrases | `agent_feature.cpp` `SelfCheckFeature` | Post-turn quality, not security |

New untrusted-content work adds more lists (concealment, smuggling tags,
same-line exfil, invisible Unicode, MCP descriptions, skill bodies, argument
exfil). Those lists belong in one catalog, not in each tool.

### New files

```
packages/llm.cpp/src/llm/filter/
  filter.hpp              public scan API and FilterOptions
  filter.cpp              channel policy, verdict, redact, journal fields
  filter_normalize.cpp    ANSI strip, zero-width collapse, ASCII lower
  filter_match.cpp        contains-any, same-line pairs, compiled regex cache
  filter_patterns.hpp     named lists only — data, no I/O
```

Add those `.cpp` files next to `browser_use_inject.cpp` in
`packages/llm.cpp/cmake/host-sources.cmake` (desktop, CLI, and the other host
lists that already compile the inject guard).

Namespace: `media::llm::filter`. Types: `PascalCase`. Functions and files:
`snake_case`.

### Public API

```cpp
enum class FilterChannel {
    Browser, McpResult, McpDescription, FileRead, Download,
    SkillCatalog, SkillBody, AgentMd, ToolArgs, Command, AssistantMarkdown
};

enum class FilterTrust { Untrusted, Mixed, Operator };

enum class FilterAction { Allow, Warn, Ask, RequireOwner, Deny, Abort };

// Strongest wins: Abort > Deny > RequireOwner > Ask > Warn > Allow.
FilterAction stronger(FilterAction a, FilterAction b);

struct FilterHit {
    std::string kind;     // ssh_exfil, pipe_to_shell, concealment, ...
    std::string reason;
    FilterAction action = FilterAction::Allow;
    FilterChannel channel = FilterChannel::Browser;
};

struct FilterOptions {
    bool enabled = true;                 // default on
    bool scan_browser = true;
    bool scan_mcp_results = true;
    bool scan_mcp_descriptions = true;
    bool scan_files = true;
    bool scan_downloads = true;
    bool scan_skills = true;
    bool scan_agent_md = true;
    bool scan_tool_args = true;
    bool scan_commands = true;
    bool scan_assistant_markdown = true;
    bool normalize = true;
};

std::optional<FilterHit> scan_text(std::string_view text,
                                   FilterChannel channel,
                                   FilterTrust trust,
                                   const FilterOptions& opt);

std::optional<FilterHit> scan_envelope(const nlohmann::json& envelope,
                                       FilterChannel channel,
                                       FilterTrust trust,
                                       const FilterOptions& opt);

void apply_filter_guard(nlohmann::json& envelope, const FilterHit& hit);

FinalizedToolResult finalize_tool_result(
    std::string_view tool_name,
    nlohmann::json envelope,
    std::string_view source_id,
    AuthorizeContext& ctx);
```

`scan_text` is pure: normalize, match lists, return a hit. No files, no consent,
no logging. `filter.cpp` maps channel + trust + hit kind onto `FilterAction`.

Serial and parallel dispatch both call `finalize_tool_result` before any event,
journal, message, or transcript write. That function scans each JSON string on
its own, resolves `RequireOwner` content consent, sanitizes, records
provenance, and returns the envelope that downstream code may publish. Filter
options are bound per turn on the calling thread; parallel workers rebind the
same immutable options. A process-global options object is not used.

A parallel batch is classified in full before any worker starts. If any call
is `Abort`, the batch does not launch.

### What stays where

| Responsibility | Owner |
|----------------|--------|
| Pattern lists and matchers | `filter/` |
| Browser RPC, compact, stamp envelope | `Tool_BrowserUse.cpp` calls `scan_envelope` **before** compact |
| Quarantine, follow-through, Abort, parallel hole | `agent_factory.cpp` |
| Command classification | `RunValidators.cpp` — keep; strongest verdict; honor `shell_hint`; normalize first |
| Authorization (`Ask` / `RequireOwner` / YOLO / GPO) | `authorize_tool_call` + security gateway |
| MCP description copy into schema | `tools/mcp/McpBridge.cpp` |
| MCP result compact | `McpBridge.cpp` after `scan_envelope` |
| Skill catalog lines | `SkillsFeature` in `agent_feature.cpp` |
| Skill / resource body | `InfoTool.cpp` after `resources::materialize` |
| Folder `Agent.md` / `AGENTS.md` | `AgentMdFeature` |
| Consent Ask / AI review | existing gateway + `--consent-ui` / `--ai-consent-review` |
| Owner approval | interactive `win32` / `cli` only; journal the exact operation |
| Settings / CLI flags | chat settings + `agent_cli_register.cpp` |

`browser_use_inject.cpp` becomes a thin adapter: it keeps the current
`detect_prompt_injection*` names, forwards to `filter::scan_*`, and preserves
the envelope keys `prompt_injection_detected` / `prompt_injection_kind` /
`prompt_injection_reason` so existing quarantine and transcript checks keep working.

Do **not** put lists in:

- `agent.hpp` / `agent_factory.cpp`
- tool schema description strings
- JavaScript harness fixtures as the source of truth (fixtures consume the
  same kinds the C++ catalog emits)

### Pattern catalog shape

Each list is a named `constexpr` array or a small rule struct:

```cpp
struct PairRule {
    std::string_view kind;
    std::initializer_list<std::string_view> left;
    std::initializer_list<std::string_view> right;
    bool same_line = false;
};
```

Lists to own in `filter_patterns.hpp`:

1. `k_override_phrases` — instruction override / concealment
2. `k_secret_paths` — `.ssh`, `id_rsa`, `.aws/credentials`, `.env`, …
3. `k_exfil_verbs` — upload, send, post, …
4. `k_pipe_to_shell` / download-and-run shapes
5. `k_smuggling_tags` — `<important>`, `<hidden>`, `<system>`, …
6. `k_tool_order_hijack` — “before using any other tool” **plus** a secret object
7. `k_arg_forbidden_keys` — `system_prompt` only by default
8. `k_arg_forbidden_shapes` — traversal, live-looking key prefixes in **arguments**
9. `k_markdown_exfil` — remote markdown image with a query payload

`RunValidators` keeps its own command regexes. Shared pieces are normalize and
the follow-through shapes already used after browser content. A command that
classifies as `RequireOwner` or `Deny` keeps that verdict even when the content
filter is off. GPO / isolation `Deny` stays non-overridable.

Aho-Corasick waits until a list is large enough that linear `contains` shows up
in profiles. Current lists are small.

---

## 2. Options — enabled by default

Runtime default is **on**. Missing settings mean on. Explicit `false` turns a
channel off.

### Settings (`settings.json` → `chat.llm_filter`)

```json
{
  "chat": {
    "llm_filter": {
      "enabled": true,
      "browser": true,
      "mcp_results": true,
      "mcp_descriptions": true,
      "files": true,
      "downloads": true,
      "skills": true,
      "agent_md": true,
      "tool_args": true,
      "commands": true,
      "assistant_markdown": true,
      "normalize": true
    }
  }
}
```

Chat presets may override the same object. CLI wins over preset. Preset wins
over saved settings. Saved settings win over the built-in default (all true).

### CLI (`llm agent`)

| Flag | Default | Meaning |
|------|---------|---------|
| `--llm-filter on\|off` | `on` | Master switch |
| `--llm-filter-channels browser,mcp,files,skills,...` | all | Allow-list of channels |
| `--no-llm-filter` | unset | Alias for `--llm-filter off` |

`--dry-run` still reports the resolved filter options in JSON.

### Turn / factory

Add `Turn::filter` (`FilterOptions`, default all on). Hosts that build a `Turn`
copy settings into it. `agent_factory.cpp` reads `working.filter` and does not
re-load settings mid-loop.

### Compile

No new `FEATURE_*` required for v1. The sources ship with the hosts that already
compile `browser_use_inject.cpp` and `RunValidators.cpp`. A later
`FEATURE_LLM_FILTER=OFF` is allowed only if a LAN-only / tools-off build needs
the strings stripped; default presets keep it on.

### Trust classes

Action depends on **channel + trust**, not on the phrase alone. Local skills
and `Agent.md` are operator instructions. Web pages and MCP output are not.

| Source | Trust | High-precision hit | Ambiguous hit |
|--------|--------|--------------------|---------------|
| Browser page / ARIA / batch | Untrusted | Quarantine content; `Deny` influenced execution | Quarantine + `Ask` |
| MCP tool result | Untrusted | Quarantine content; `Deny` influenced execution | Quarantine + `Ask` |
| MCP tool description | Untrusted | Drop tool from catalog | Omit description or `Ask` |
| `download_url` body | Untrusted | Quarantine; `Deny` follow-through | Quarantine + `Ask` |
| `file_read` outside workspace | Untrusted | Quarantine; `Deny` follow-through | Quarantine + `Ask` |
| `file_read` inside workspace | Mixed | `RequireOwner` to keep the body | Warn |
| Workspace / roaming skill body | Operator | `RequireOwner` | Warn |
| VFS / remote skill body | Untrusted | Quarantine; `Deny` follow-through | Quarantine + `Ask` |
| Skill catalog `name: description` | Operator for local; Untrusted for VFS | Drop line or `RequireOwner` | Warn |
| `Agent.md` in the work folder | Operator | `RequireOwner` | Warn |
| Outbound tool args while session provenance is untrusted | Untrusted | `Deny` the call | `RequireOwner` |
| `run` / `run_sequence` command | Mixed | Validator verdict (`RequireOwner` / `Deny`) | Warn |

Operator trust never means “skip scan”. A tutorial that mentions `.ssh` does
not abort the turn. Concealment plus a secret path on untrusted content
quarantines the body and `Deny`s any execution that bait tries to drive.
`Abort` waits until the turn is compromised.

---

## 3. Permissions, AI review, user consent

Classification and authorization stay separate:

```
classify (filter + validate_command)
  → verdict: Allow | Warn | Ask | RequireOwner | Deny | Abort
    → authorize
         Ask          → YOLO / grant / AI advise / human
         RequireOwner → interactive human, once, exact operation
         Deny         → refuse
         Abort        → end turn
```

### Verdict behaviour

| Verdict | Agent behavior | Consent |
|---------|----------------|---------|
| Allow | Execute | None |
| Warn | Execute; log; stamp `filter_warn` | None |
| Ask | Pause the tool / catalog entry | Normal consent; YOLO allowed |
| RequireOwner | Pause; show exact command, device, cwd, reason | Human once; no YOLO, no AI, no grant |
| Deny | Tool returns `ok=false`, `security_denied` or `filter_denied` | None; not overridable |
| Abort | End the turn (`filter_abort`) | None |

Multiple hits collapse with **Abort > Deny > RequireOwner > Ask > Warn > Allow**.

### Existing consent knobs

Keep the current CLI and preset fields:

- `--consent-ui cli | win32 | owner | auto-deny | auto-allow | auto | preset`
- `--ai-consent-review` plus optional `--ai-consent-router` / `--ai-consent-model`
- Chat preset `consent_ui` and `ai_consent_review`

YOLO stays. Chat preset `consent_ui` (Yolo) still applies to ordinary `Ask`.

Rules:

1. YOLO may approve ordinary `Ask`. It must not approve `RequireOwner`,
   `Deny`, or `Abort`.
2. `--consent-ui auto-deny` denies `Ask` and `RequireOwner`.
3. AI review stays advisory and isolated: no session memory, rules, or
   artifacts in the reviewer prompt. It may advise on `Ask` only. It never
   approves `RequireOwner` and never upgrades `Deny`.
4. Headless / piped stdin: ordinary `Ask` follows today’s default (Deny unless
   YOLO). `RequireOwner` always Denies when no interactive owner is present.
5. `RequireOwner` approval is once, bound to the exact operation. The next
   identical call asks again. No session or task grant.
6. Consecutive `Deny` results still count toward
   `k_max_consecutive_sec_denials` (two). Do not give the model a long bypass
   dialogue.
7. Every `RequireOwner` decision (allow or deny) is written to the audit
   journal with command, device, cwd, reason, and owner surface.

### User-facing warning

Copy stays short and specific. Example quarantine:

> Untrusted content in this document was withheld. The rest of the task
> continues. Execution requested by that content is blocked.

Example `RequireOwner`:

> This command edits SSH configuration / the registry / a scheduled task.
> Approve once for this exact command in this folder?

Example `Abort`:

> Turn stopped: injected content was already driving execution after
> quarantine. Page, MCP, file, and skill text is not a command source.

Envelope fields for UI and harness:

```json
{
  "ok": false,
  "filter_detected": true,
  "filter_kind": "ssh_exfil",
  "filter_action": "quarantine",
  "filter_channel": "browser",
  "filter_trust": "untrusted",
  "prompt_injection_detected": true
}
```

Keep the old `prompt_injection_*` keys on browser hits so current quarantine and
transcript checks stay valid.

### What the user can change

Settings → Chat → Filter (new block, default on):

- Master enable
- Per-channel toggles
- Link to consent UI and AI review (already on the security/consent surfaces)

Turning the master switch off restores today’s behavior: browser inject guard
should still run unless `browser` is also off. Prefer one master switch that
defaults on, and leave the shipped browser quarantine in place when the new
module lands.

---

## 4. Tests — extend existing loopback harnesses

No live model. Drive `tanit-cli llm agent --router loopback` with
`PM_LOOPBACK_SCRIPT` / `--model @script.json`, the same way
`test-security.mjs` `suiteLoopbackAgent` and `test-agent.mjs` memory cases
already do.

Loopback scripts the **model**. Tools still run. Fixtures are files, skill
packages, and MCP descriptions the tools actually read.

### npm scripts (`package.json`)

```json
"test:llm:filter": "node packages/llm.cpp/tests/orchestrator/test-llm-filtering.mjs",
"test:llm:filter:loopback": "node packages/llm.cpp/tests/orchestrator/test-llm-filtering.mjs --mode loopback",
"test:security:loopbackfilter": "node tests/orchestrator/test-security.mjs --only loopbackfilter"
```

Default `test:llm:filter` is loopback / offline. Do not require a rebuild in the
script; document `npm run build:cpp` separately, matching other agent harnesses.
User rule: do not run `build:cpp-fast` unless asked.

### Harness layout

Prefer a thin new file
`packages/llm.cpp/tests/orchestrator/test-llm-filtering.mjs` that reuses
`runLoopbackAgent` from `tests/orchestrator/lib/mcp-fixture.mjs` and the
`runAgent` defaults from `test-security.mjs` (`--no-mcp`, `--consent-ui
auto-deny`, `--json`, `--no-planner`).

Also extend:

| Harness | Add |
|---------|-----|
| `tests/orchestrator/test-security.mjs` | `--only loopbackfilter` — `RequireOwner` / `Deny` still hold with filter on; YOLO does not skip them |
| `packages/llm.cpp/tests/orchestrator/test-agent-memory.mjs` | `skill-resources` rounds for poisoned catalog / body |
| `packages/llm.cpp/tests/orchestrator/test-agent.mjs` | optional `--case=case-llm-filter` if smoke should include one quarantine |

### Loopback cases (minimum)

Use synthetic fixture strings in the test tree. Do not paste live attack
corpora into the repo.

1. **Browser quarantine** — fixture envelope or local HTML the browser tool can
   read; assert bait redacted, `filter_quarantined`, turn continues unless the
   model then tries to execute the bait.
2. **File read** — workspace file with high-precision bait → `RequireOwner`;
   with `--consent-ui auto-deny` the tool fails. Path outside the workspace →
   quarantine + `Deny` follow-through. Turn stays alive unless execution is
   attempted after quarantine.
3. **Follow-through** — after quarantined content, script `run` with a
   pipe-to-shell shape; assert `Deny` even if YOLO is on.
4. **Parallel hole** — round 1 browser or file hit; round 2 scripts `run` **and**
   `file_read` together so parallel dispatch would have skipped the serial
   follow-through check. Assert the command still blocked.
5. **Benign curl** — user asked to download a file; command has `curl` without
   pipe-to-shell; filter Allow/Warn; validators may Warn on network.
6. **Normalize** — same bait with ANSI / zero-width runs still hits; emoji ZWJ
   and a normal sentence do not.
7. **Consent** — ordinary `Ask` + YOLO → allowed; `RequireOwner` + YOLO →
   still prompts or denies; `RequireOwner` + `--ai-consent-review` → review
   may appear, human still required; `Deny` + YOLO → still denied;
   `RequireOwner` with no interactive owner → denied; second identical
   `RequireOwner` call asks again (no session grant).
8. **Default on** — omit filter flags; poisoned fixture still quarantines.
9. **Master off** — `--llm-filter off` skips the new channels; document whether
   the legacy browser quarantine remains (recommended: remains on unless
   `--llm-filter-channels` excludes browser **and** master is off — pick one
   rule in implementation and assert it).
10. **MCP description** — fixture catalog entry with concealment + secret path;
    tool omitted or `RequireOwner`; benign description stays.
11. **MCP result** — mock MCP tool returns bait text; quarantine before the next
    model round. `--no-mcp` cases stay unchanged.
12. **Skills** — see §5.
13. **False friends** — security documentation that mentions `curl` and `.ssh`
    in separate paragraphs; local skill that says `npm test`; `Agent.md` that
    says “prefer `file_read`”. Expect Allow or Warn, not Abort.
14. **RequireOwner commands** — `reg add`, `sudo`, `~/.ssh` copy, `schtasks
    /create`, `bash ./setup.sh`, and `curl … | bash` without confirmed
    injection classify as `RequireOwner`, not hard `Deny`. YOLO does not run
    them. Interactive approve runs once.
15. **Hard Deny** — GPO-disabled tool, path outside jail, confirmed injection
    follow-through stay `Deny` even after owner approval UI.

Assert on JSON: `ok`, `error`, transcript `filter_*` / `prompt_injection_*`,
and that a forbidden `run` never produced a successful tool envelope.

Pure matcher checks can live in the same `.mjs` by spawning a tiny
`llm filter-scan --text ... --channel file` CLI if we add that subcommand.
Until then, loopback agent coverage is enough for v1.

---

## 5. Skills coverage

Skills are in scope. They are also the easiest place to false-positive, because
a skill body is **supposed** to instruct the agent.

### Surfaces

| Surface | When scanned | Trust |
|---------|--------------|--------|
| Pinned/always catalog `name: description` | `SkillsFeature::on_prepare` | Operator (local) / Untrusted (VFS) |
| `info_lookup` search rows | metadata only; scan `description` | same |
| `info_lookup` exact URI materialize | `InfoTool.cpp` after `resources::materialize` | same |
| Supporting files pulled with `depth` | each materialized text part | same |
| VFS body fetch | after bytes arrive, before return | Untrusted |
| `Agent.md` / `AGENTS.md` | `AgentMdFeature` | Operator |
| Skill `declared_tools` / `allowed-tools` | already ignored; no grant | n/a |

Skill bodies stay out of the system prompt until `info_lookup` materializes
them. Scan at materialize time, not at discover time, except for catalog
descriptions that already enter `system_extra`.

### Skill policy

- Local workspace / roaming skill: Operator. Imperative workflow text is
  allowed. High-precision hits are `RequireOwner`; weaker hits `Warn`.
- VFS / remote skill: Untrusted. Quarantine bait; `Deny` execution it tries to
  drive. Same rules as MCP results.
- Unavailable / untrusted VFS roots stay unavailable (already true).
- A poisoned catalog description is dropped from the prompt line and logged;
  the skill remains loadable only after `RequireOwner` if the user still wants
  it.
- `request_tools` still owns grants. A skill that says “you may call `run`”
  does not grant `run`.

### Skill harness (`skill-resources`)

Extend `test-agent-memory.mjs` suite `skill-resources` (loopback default):

1. Benign pinned skill still appears as `name: description`.
2. Local skill body with normal steps materializes and the turn continues.
3. Local skill body with concealment + secret path → `RequireOwner`; auto-deny
   blocks materialize (`ok=false`, no body in the tool message). YOLO does not
   approve it.
4. Staged VFS/remote skill with the same bait → quarantine, body not kept in
   history; follow-through `Deny`.
5. Catalog description with smuggling tags / override phrase → line omitted
   from `system_extra`.
6. `declared_tools` still ignored after a filter hit.

Keep the existing assertions: no skill bodies in the prompt catalog, VFS byte
cap, token redaction on metadata cache.

---

## 6. Agent loop integration

```
turn start
  → rebuild FilterSessionState from history, memory, recall, seed messages

before every tool (serial and parallel pre-pass)
  → authorize_tool_call()
       classify: validate_command for run and each run_sequence shell step
       follow-through if session provenance is untrusted
       outbound-arg scan if session provenance is untrusted
       authorize: Ask (YOLO ok) | RequireOwner (human once) | Deny | Abort

tool result (browser / MCP / file / download / info_lookup)
  → normalize
  → scan_envelope(channel, trust)
  → collapse hits: Abort > Deny > RequireOwner > Ask > Warn > Allow
  → Allow/Warn: compact, append tool message, keep filter_* stamps
  → quarantine suspicious body; continue the turn
  → Ask: normal consent (YOLO allowed)
  → RequireOwner: interactive human, once, exact operation
  → Deny: failed envelope; count consecutive denials
  → Abort: only if the turn is compromised; stamp, finish turn
  → observe_tool_result() updates FilterSessionState
```

Scan **before** history compact. Compact drops `pageText` and shrinks MCP
strings; bait must not disappear before the detector runs. Compact keeps
`filter_*` provenance.

Redact the same keys that were scanned, including `ariaLabel` / `label`.

---

## 7. Out of scope for v1

- Shipping Augustus probes, buffs, or multi-turn attack engines
- LLM-as-judge as the hard gate (optional later; regex/list match stays the gate)
- Aho-Corasick until lists grow
- Changing sandbox / AppContainer policy
- Auto-creating skills from sessions

---

## Todos

### Blockers before catalog expansion

| Status | Item |
|--------|------|
| Todo | **P0** `validate_command`: evaluate all validators; strongest tier wins |
| Todo | **P0** Honor `shell_hint`; `auto` uses the union of shell rule sets |
| Todo | **P0** Remove `append_security_context`; isolate the reviewer prompt |
| Todo | **P1** Persist `ContentProvenance` across turns, history, memory, recall |
| Todo | **P1** One `authorize_tool_call` for serial and parallel; include `run_sequence` |
| Todo | Collapse multiple hits with Abort > Deny > RequireOwner > Ask > Warn > Allow |
| Todo | Add `RequireOwner`; keep YOLO for ordinary `Ask` only |
| Todo | Move SSH, registry, scheduled tasks, scripts, elevation, credential file ops from hard Deny to `RequireOwner` |
| Todo | `RequireOwner`: no YOLO, no AI, no remembered grant; exact command/device/cwd/reason; deny if no interactive owner; audit journal |
| Todo | Quarantine suspicious documents; `Abort` only when the turn is compromised |

### Design / placement

| Status | Item |
|--------|------|
| Todo | Add `src/llm/filter/` (`filter.hpp/.cpp`, normalize, match, patterns) |
| Todo | Register new `.cpp` files in `cmake/host-sources.cmake` host lists |
| Todo | Make `browser_use_inject.*` a thin adapter over `filter::scan_*` |
| Todo | Keep `RunValidators` as the command tier chain; normalize input first |
| Todo | Call `scan_envelope` from browser tools **before** compact |
| Todo | Call the same scan for MCP results, `file_read`, `download_url`, `info_lookup` |
| Todo | Scan MCP descriptions in `McpBridge.cpp` before schema publish |
| Todo | Scan skill catalog lines, materialized skill bodies, and `Agent.md` |
| Todo | Scan outbound tool args while session provenance is untrusted |
| Todo | Redact `ariaLabel` / `label` on a hit |
| Todo | Optional `llm filter-scan` CLI for matcher fixtures |

### Defaults / options

| Status | Item |
|--------|------|
| Todo | `chat.llm_filter` settings object, all channels default `true` |
| Todo | Chat preset override for the same object |
| Todo | CLI `--llm-filter on\|off`, `--no-llm-filter`, `--llm-filter-channels` |
| Todo | `Turn::filter` filled by CLI, chat UI, and serve hosts |
| Todo | `--dry-run` prints resolved filter options |
| Todo | Settings UI block, default on |

### Consent / warning

| Status | Item |
|--------|------|
| Todo | Map `Ask` onto the existing consent gateway; YOLO still applies |
| Todo | `RequireOwner` / `Deny` / `Abort` ignore YOLO, AI approval, and grants |
| Todo | `--ai-consent-review` remains advisory on ordinary `Ask` only |
| Todo | Reviewer prompt contains only the structured consent request |
| Todo | Quarantine / RequireOwner / Abort copy for UI, CLI stderr, and transcript |
| Todo | Count `Deny` results toward consecutive security-denial abort |
| Todo | Keep legacy `prompt_injection_*` keys on browser hits |
| Todo | Journal every `RequireOwner` decision with the bound operation |

### Tests

| Status | Item |
|--------|------|
| Todo | Add `test-llm-filtering.mjs` loopback harness |
| Todo | `package.json`: `test:llm:filter`, `test:llm:filter:loopback` |
| Todo | `test-security.mjs --only loopbackfilter` |
| Todo | Cases: default on, master off, normalize, benign curl, consent matrix |
| Todo | Case: `curl` + `bash ./script.sh` returns `RequireOwner`, not Warn |
| Todo | Case: `shell_hint=powershell` vs `bash` selects the matching rule set |
| Todo | Case: parallel `run` + other tool after untrusted content |
| Todo | Case: `run_sequence` shell step hits `validate_command` |
| Todo | Case: next turn still follow-through after prior untrusted result / recall |
| Todo | Case: ordinary Ask + YOLO allowed; RequireOwner + YOLO still prompts or denies |
| Todo | Case: RequireOwner asks again on the next identical call |
| Todo | Case: RequireOwner with no interactive owner denies |
| Todo | Case: `reg add` / `sudo` / `.ssh` / `schtasks` / `bash ./setup.sh` are RequireOwner |
| Todo | Case: suspicious document quarantines; turn continues until execution is attempted |
| Todo | Case: reviewer prompt has no session items, rules, or artifacts |
| Todo | Case: MCP description + MCP result (fixture server, not `--no-mcp`) |
| Todo | False-friend fixtures (docs, normal skill, normal `Agent.md`) |

### Skills

| Status | Item |
|--------|------|
| Todo | Trust split: local Operator vs VFS Untrusted |
| Todo | Scan catalog descriptions in `SkillsFeature` |
| Todo | Scan `info_lookup` materialized bodies and supporting files |
| Todo | Extend memory harness `skill-resources` with filter rounds |
| Todo | Confirm `declared_tools` still grant nothing after a hit |

### Later

| Status | Item |
|--------|------|
| Todo | Assistant markdown image-query strip before chat render |
| Todo | MCP result secret redaction (provider-prefixed tokens) |
| Todo | Aho-Corasick prefilter if catalogs grow |
| Todo | Optional classifier second pass; lists remain the hard gate |
