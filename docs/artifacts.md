# Run-tool artifact collection

Date: 2027-01-01  
Status: Slice A and Slice B shipped on Windows; Slice C and Slice D remain  
Scope: agent `run` (and xblox `shell`, which calls the same runner)  
Watch roots for the first slice: **cwd** and allowlisted **config_dir** subtrees

Chat already shows files that path tools declare. `write_file`, `download_url`, and the image tools put `results[].output_path` on the envelope. `ChatWebPanel` turns those paths into `role:'file'` / `role:'image'` bubbles. `chat-next` filmstrip collection reads those bubbles. Session memory harvests the same `output_path` rows.

`run` returns `ok`, `exit_code`, `stdout` / `stderr`, and optional clipped `stdout_file` / `stderr_file`. It never reports files the command wrote. The chat filmstrip, viewer reload, journal recovery, and `CaptureWriteArtifacts` therefore miss them.

This plan closes that hole in user space, with no administrator elevation. Discovery uses the existing `media::FileWatcher`. Harvested paths then enter the same sink shape xblox and CLI already use.

Filesystem notifications provide **evidence of changes**. The collector decides which of those changes are appropriate to expose as artifacts. That distinction survives into the envelope, chat, and agent memory.

---

## 1. Goal

After a successful or partial `run`, Tanit lists surviving files that changed under the watched roots, even when the model never names them.

Example: extract audio, normalize, transcribe. The chat strip shows `interview.wav`, `interview.srt`, `interview.md` with the existing preview / reveal / attach actions. Inferred files use the UI label **Files changed**.

The first slice watches:

| Root | Source | Why |
|---|---|---|
| **cwd** | pinned agent folder, else process cwd, else fallback work folder (`RunTool::execute`) | Commands inherit the Explorer / agent folder and usually write beside the inputs. |
| **config_dir allowlist** | per-invocation `agent-temp/outputs/<tenant>/<account>/<session>/<invocation>` | Agent scratch that is meant to be user-facing. Downloads and everything else under config_dir stay excluded. |

Writes outside those trees stay undiscovered. A later slice can add explicit output directories parsed from the command, or extra roots the user pins.

Linux and macOS stay on the radar. The collector API is platform-neutral. Until `FileWatcher` grows inotify / FSEvents backends, those hosts use snapshot-diff for that root.

---

## 2. Existing pieces to reuse

### 2.1 Path-tool envelope

`build_envelope()` copies `PerFileResult::output_path` into each `results[]` row. `ChatWebPanel_Agent.cpp` walks `envelope.results` for **any** tool and appends a file or image bubble when `output_path` is set. Journal code in `agent_factory.cpp` copies the same field into `output_paths`. `surface_output_paths()` does the same for voice / phone transcripts.

`run` must keep its current stdout fields **and** add `results[]` rows with `output_path`. Chat-next needs no new harvest rule if those bubbles appear.

### 2.2 Xblox `ArtifactLedger` and CLI `emit_run_artifact`

Xblox hosts attach `ArtifactLedger` as `options.event_sink`. Blocks that write files declare typed path results (`fsWrite` → `ParamKind::file_path`). The ledger dedupes, live-notifies UI over `cmd_ipc` (`xblox_artifact`), snapshots `artifacts.files`, and persists an MRU.

CLI commands call `media::commands::emit_run_artifact(path, source, message)`. That bag is process-global, live-notifies the same `xblox_artifact` verb, collapses bulk sibling writes to the parent folder, and drains into the finish toast.

Borrow the sink contract: normalize, require existence, dedupe, cap, snapshot, optional live notify. Keep a **per-invocation** bag for chat. The CLI bag is process-global and would mix concurrent agent sessions in one UI process.

Xblox `shell` calls `media::llm::run::execute`. Once `run` reports `output_path`, the shell event can carry those paths and the existing ledger will harvest them.

### 2.3 `media::FileWatcher`

Header: `packages/commons.cpp/src/fs/file_watcher.hpp`.

- Win32: `ReadDirectoryChangesW`, overlapped I/O, worker thread, 64 KiB buffer, recursive flag, overflow as `OverflowRescan`, watch loss as `WatchLost`.
- Linux / macOS: stub. `Watch()` returns false.
- One directory per instance. Re-pointing stops the previous watch. The session cache never re-points a subscription that an invocation still holds.
- `Watch()` returns only after the first `ReadDirectoryChangesW` has been submitted, or after startup has failed.
- Callback runs on the worker thread. Collect into a mutex-protected history; never touch UI from the callback. Callbacks must not call `Stop()`, `Watch()`, or destroy their own watcher.

`FolderFsWatcher` is the file-panel watcher (HWND, non-recursive). Leave it alone.

Current consumers (daemon command dir, scheduler, settings IPC, hotkeys, gallery) watch one folder. Extending the API must keep that single-folder `Watch()` working.

Do **not** introduce `FileWatchSet` in this slice. The session subscription cache already owns multiple watchers, identifies their roots, handles independent failure, and manages lifetimes.

---

## 3. Design

```text
run invocation
    │
    ├─ resolve cwd + config allowlist roots
    ├─ SessionWatchCache.acquire(session_id, invocation_id, immutable roots)
    ├─ record WatchCursor.first_sequence per subscription
    ├─ spawn (existing Job Object / ProcessRunner)
    ├─ wait for process tree
    ├─ adaptive settle (20 ms grace, 40 ms quiet, 250 ms cap)
    ├─ harvest events in [first_sequence, last_sequence]
    ├─ confirm surviving regular files, grants, junctions, allowlist
    ├─ attach envelope.results[].output_path + provenance
    ├─ optional emit_run_artifact for status / MRU
    └─ ChatWebPanel / memory / journal consume output_path as today
```

Attribution is **workspace-inferred**: a path that appeared or changed under a watched root during this invocation. Writer PID is unavailable without ETW or a minifilter. A file the user saves in cwd while the command runs can be credited to the agent. Document that limit.

### 3.1 Session-scoped watch cache

`run` fires several times in one turn. Parallel tool dispatch is on by default, and captured runs are already concurrent. Task id is thread-local (`set_current_task_id` / `set_capture_session_id`).

Cache key:

```cpp
struct WatchKey {
    std::string session_id;
    std::filesystem::path root;
    bool recursive;
};
```

Empty session id does **not** collapse to a shared `"unscoped"` entry. Each anonymous invocation gets its own cache identity.

Each subscription is immutable:

- one `FileWatcher` for one canonical root
- bounded, sequence-numbered event history
- overflow / watch-lost flags
- `shared_ptr` held by every in-flight invocation that needs that root

Lifetime:

1. First `run` that needs a root starts a recursive watch on that root.
2. Later `run` calls reuse the same subscription when session, root, and recursive flag match.
3. A cwd change acquires a **new** subscription. It never re-points a watcher another invocation still holds.
4. Each invocation records `WatchCursor { first_sequence, last_sequence }` and harvests that interval at finish.
5. Parallel `run` calls may both see the same new file. Envelope harvest still dedupes per tool result, and chat filmstrip dedupes by path.
6. Drop idle subscriptions after the last holder releases them, or after an idle timeout (start with 2 minutes). Process shutdown stops every watcher.

Do **not** keep a process-wide watcher for all sessions. Multi-tenant chat hosts several task ids in one process.

Do **not** clear a shared event bag at invocation start. Parallelism makes that unsafe.

When `Watch()` returns false (Linux/macOS today, or a root that cannot be opened), skip live events and use snapshot-diff for that root.

### 3.2 What to collect

Windows first slice uses **watcher events only**. Do not walk a large repository twice for every shell command.

Keep a surviving path when all of these hold:

- it is a regular file that still exists after settle
- it is under an allowed root after final-path resolution
- watcher evidence is `Added`, `RenamedNew`, or `Modified` (or snapshot-diff when that root has no live watch)
- no path component is on `media::exclude::is_default_excluded`
- config_dir paths pass the allowlist in §3.3
- existing read / visibility grants allow publishing the path
- it is not a Tanit bookkeeping file

Treat `Added` and `RenamedNew` as creates. Treat `Modified` as a rewrite. Drop `Removed` / `RenamedOld` from the artifact list. Directories are not artifacts. If a directory is moved into cwd, enumerate eligible incoming children within the remaining budget.

When a valid baseline exists, compare fingerprints. Absence from a **truncated** snapshot does not establish creation. For incomplete baselines:

- compare known entries
- accept independent watcher evidence
- do not classify unknown entries as new without supporting evidence
- mark coverage incomplete

Permission-denied subdirectories also mark coverage incomplete.

Cap: 64 files per invocation. If more survive, keep the newest 64 by mtime and set `artifacts_truncated: true`. Separate that from `artifacts_incomplete: true`, which means files may have been missed.

A failed command can still produce useful files. Preserve the command's original failure status independently of successful artifact discovery.

### 3.3 Filters

**cwd**

- skip default exclude components (`.git`, `node_modules`, build caches, …)
- skip editor swap / temp names: `*.tmp`, `*.temp`, `~$*`, `*.swp`
- skip the run capture dumps if cwd happens to be `agent-temp/run`
- if a path also lies under config_dir, apply the config allowlist even when cwd is a parent of config_dir or is itself inside config_dir

**config_dir** — explicit allowlist. Watching the whole configuration tree is unnecessary notification traffic; watch the approved subdirectories directly when they exist.

| Path | Collect |
|---|---|
| `agent-temp/outputs/` | Yes |
| Per-invocation output directory | Yes |
| Approved downloads directory | Yes |
| `agent-temp/run/` capture dumps | No |
| `sessions/`, `sessions_raw/` | No |
| `logs/` | No |
| Database files, SQLite sidecars, Postgres `pg_wal` / `pg_xlog`, settings, pairing, memory, credentials | No |
| Everything else under config_dir | No by default |

The agent writes session logs, memory, and settings while `run` is in flight. Those paths must not appear as command artifacts.

Clipped `stdout_file` / `stderr_file` stay on the envelope as today. They are capture dumps for `file_read`, not filmstrip artifacts.

### 3.4 Grants, junctions, and later revalidation

A discovered file must never automatically extend the agent's access permissions.

Validate before publishing:

- existing read / visibility grants (`llm_fs_guard_deny_reason`)
- session and account scope
- resolved filesystem destination
- junctions and symbolic links
- sandbox-to-host path mapping
- configuration exclusions

A lexical prefix comparison alone is insufficient. On Windows, open the file and resolve the destination with `GetFinalPathNameByHandleW`. Reject a path whose final destination leaves the allowed root.

Revalidate permissions when opening or attaching the file later.

### 3.5 Envelope

Keep the current run object. Add provenance:

```json
{
  "ok": true,
  "exit_code": 0,
  "stdout": "...",
  "stderr": "...",
  "cwd": "C:/work/session",
  "results": [
    {
      "path": "C:/work/interview.wav",
      "output_path": "C:/work/interview.wav",
      "ok": true,
      "result": {
        "bytes": 44040192,
        "source": "run",
        "attribution": "workspace_inferred",
        "change": "created",
        "root": "cwd"
      }
    }
  ],
  "artifacts_truncated": false,
  "artifacts_incomplete": false
}
```

Failed runs still attach files that survived (partial ffmpeg output is useful). Cancelled / timed-out runs do the same after the job is reaped.

`simple_ok` / current run envelope stay valid for callers that ignore `results`.

For `run_sequence`, revalidate and deduplicate merged paths at sequence completion. A later step may have deleted or replaced an earlier output.

### 3.6 Chat, memory, viewer

| Surface | Change |
|---|---|
| `ChatWebPanel_Agent.cpp` | Already appends bubbles from any `results[].output_path`. Add `run` (and `run_sequence` if it forwards child paths) to the `UWM_TOOL_FILE_WRITTEN` list so an open viewer reloads. Label inferred files **Files changed**. |
| `ChatWebPanel_Media.cpp` | Same harvest for realtime delegated runs. |
| `chat-next` | No harvest change if bubbles arrive. |
| `tool_produces_path_artifact` | `"run"` and `"run_sequence"` are path-artifact tools. Summaries use `"Files changed"`. Session memory keeps `invocation_output`, `explicit`, and `process_correlated` rows. `workspace_inferred` and `ambiguous` stay on the local envelope. |
| Journal / `surface_output_paths` | Already copy `results[].output_path`. |
| `run_sequence` | Each shell step goes through `run::execute`. Merge child `results` onto the sequence envelope so chat sees them. Revalidate at sequence completion. |
| Sandbox / AppContainer | Same collect after `backend.spawn`. Resolve any virtualized paths back to host paths before attach. |
| Status / MRU | Optional: `emit_run_artifact(path, "run")` after harvest. Chat filmstrip must not depend on the process-global CLI bag. |

### 3.7 `FileWatcher` contract after the Win32 fixes

Keep `Watch(folder, recursive)` as the single-directory primitive.

Required Win32 behaviour:

- Startup handshake: `Watch()` returns only after the first `ReadDirectoryChangesW` is submitted.
- Every startup failure resolves the handshake and joins the failed worker.
- Unexpected wait failures cancel and drain outstanding I/O before destroying `OVERLAPPED` / buffer.
- `ERROR_NOTIFY_ENUM_DIR` and zero-byte completion both emit `OverflowRescan`. Repeated immediate overflow must not busy-loop.
- Worker exit always clears `running_`. Unexpected death emits `WatchLost`.
- Lifecycle mutex serializes start, stop, re-point, and worker replacement.
- Callback exceptions are contained. An outer worker boundary covers allocations and path conversion.
- Paths reported to consumers are absolute.
- Notification records are bounds-checked against `transferred`.
- Asynchronous `ReadDirectoryChangesW` passes `nullptr` for `lpBytesReturned`.
- Callbacks must never call `Stop()`, `Watch()`, or destroy their own watcher.

Platform work on the radar, same header:

| Platform | Backend | First-slice behaviour |
|---|---|---|
| Windows | existing `ReadDirectoryChangesW` | live watch + overflow / watch-lost flags |
| Linux | inotify (recursive = watch each subdirectory, or fanotify if unprivileged) | snapshot-diff until the backend lands |
| macOS | FSEvents | snapshot-diff until the backend lands |
| Android | inotify where the app sandbox allows | snapshot-diff; cwd may be app-private |

`Watch()` continues to return false when the backend is missing. The collector treats that as “use snapshot for this root”.

Overflow without a valid baseline reports incomplete collection. Do not invent a pre-run fingerprint after overflow has already happened.

### 3.8 Snapshot-diff fallback

Used when watch is unavailable, and later as overflow recovery once a baseline cache exists.

Windows first slice: **no** mandatory pre-run walk.

When snapshot-diff does run:

1. Walk the root with skip-dev filters. Record `path → {size, mtime}` for regular files. Cap the walk (start with 20 000 files). If the walk hits the cap, record `snapshot_truncated`.
2. After settle, walk again. New paths and changed fingerprints are candidates **only** when the baseline is complete. A truncated baseline compares known entries and does not treat unknown paths as new.
3. Confirm each candidate still exists.

Fingerprint walk must use the same skip lists as harvest so `.git` and `models/` never enter the map.

A later slice can keep a cached baseline and apply watcher updates to it.

### 3.9 Adaptive settle

A fixed 200 ms delay is too expensive for an agent that runs many short commands.

```cpp
struct HarvestTiming {
    std::chrono::milliseconds initial_wait{20};
    std::chrono::milliseconds quiet_period{40};
    std::chrono::milliseconds maximum_wait{250};
};
```

After process-tree completion:

1. Allow a short initial notification grace period.
2. Extend while relevant notifications arrive.
3. Finish when the relevant roots become quiet.
4. Enforce an absolute deadline.

Ignore bookkeeping activity when calculating quiet time. These are initial tuning values. No fixed delay guarantees complete delivery.

---

## 4. Implementation slices

### Slice A — collector and envelope (Win32 live, others snapshot)

1. Fix `FileWatcher` Win32: startup handshake, cancellation, overflow, `WatchLost`, lifecycle synchronization, callback safety, bounds checks, absolute paths.
2. Add `run_artifacts.hpp` / `run_artifacts.cpp` beside `RunTool.cpp`.
   - resolve roots
   - immutable session subscriptions
   - sequence cursors
   - harvest + allowlist + grant / junction checks + cap
   - adaptive settle
3. Call the collector from both `RunTool::execute` paths (ProcessRunner and AppContainer).
4. Attach `results[]` / `cwd` / truncation / incomplete flags on the envelope.
5. Core tests in `src/cli/_test_fs.cpp` (`tanit-cli test core fs-watch`). No UI.

### Slice B — chat and memory

1. Add `"run"` to `tool_produces_path_artifact`. Done, with attribution filtering before persist.
2. Add `run` to ChatWebPanel viewer-reload. Done, including `run_sequence`.
3. Confirm realtime `ChatWebPanel_Media.cpp` harvest. Done.
4. Merge `run_sequence` child results and revalidate at sequence completion. Done.
5. Manual check: `run` writes a `.wav` and a `.md` in the Explorer folder; filmstrip shows both; `file_read` can open the markdown; memory items appear after the turn for invocation outputs. Workspace-inferred cwd files stay visible in chat and stay out of persistent memory.

Postgres `pg_wal` / `pg_xlog` directories are excluded from harvest. AppContainer runs receive `TANIT_OUTPUT_DIR`, `TANIT_INVOCATION_ID`, and `TANIT_SESSION_ID` through the shell command prefix, and the invocation output directory is granted to the container.

### Slice C — xblox shell ledger

1. After `run::execute`, copy harvested `output_path` values onto the shell event (`data.outputs` or typed outputs).
2. Existing `ArtifactLedger` ingest then records them with no handler rewrite beyond that payload.
3. `run_sequence` / ribbon xblox pick them up through the ledger snapshot.

### Slice D — Linux / macOS watchers

1. inotify backend for `FileWatcher` (Linux, Android).
2. FSEvents backend for macOS.
3. Keep snapshot-diff as overflow and Watch-failed fallback.
4. Same collector tests on those hosts.

### Slice E — later, not this plan

- extra watch roots (Desktop, explicit `--dst` folders)
- Tanit Drive / WinFsp workspace mounts
- USN journal catch-up for indexing
- ETW writer PID
- process-correlated attribution
- persistent baseline cache

---

## 5. File map

| File | Role |
|---|---|
| `packages/commons.cpp/src/fs/file_watcher.hpp` | Existing watcher API; add `WatchLost` |
| `packages/commons.cpp/src/fs/file_watcher_win32.cpp` | Win32 backend with startup handshake and failure reporting |
| `packages/commons.cpp/src/fs/file_watcher.cpp` | POSIX stub today; later inotify / FSEvents units |
| `packages/llm.cpp/src/llm/tools/run/run_artifacts.hpp` | Collector API |
| `packages/llm.cpp/src/llm/tools/run/run_artifacts.cpp` | Session cache, harvest, filters |
| `packages/llm.cpp/src/llm/tools/run/RunTool.cpp` | Arm / spawn / harvest / attach |
| `packages/llm.cpp/cmake/host-sources.cmake` | Add `run_artifacts.cpp` next to `RunTool.cpp` |
| `src/cli/_test_fs.cpp` | Core watcher and collector tests |
| `packages/llm.cpp/src/llm/agent_memory_artifacts.cpp` | Treat `run` as a path-artifact tool |
| `src/win/ui_next/ChatWebPanel_Agent.cpp` | Viewer reload for `run` outputs |
| `packages/xblox/src/blocks/shell_blocks.cpp` | Forward run `results` onto the shell event |
| `packages/llm.cpp/src/llm/tools/sequencer/SequencerTool.cpp` | Merge child artifact rows |

`command_finish.cpp` stays the CLI / status sink. Chat session truth stays on the tool envelope.

---

## 6. Collector API

```cpp
namespace media::llm::run {

enum class CollectionMode {
    Live,
    Snapshot,
    Hybrid,
    Unavailable
};

struct ArtifactRoot {
    std::filesystem::path path;
    enum class Kind { Cwd, ConfigDir } kind;
};

struct HarvestedArtifact {
    std::filesystem::path path;
    std::uint64_t bytes = 0;
    ArtifactRoot::Kind root;
    std::string change;       // created | rewritten
    std::string attribution;  // workspace_inferred
};

struct RootReport {
    ArtifactRoot::Kind root;
    CollectionMode mode = CollectionMode::Unavailable;
    bool overflow = false;
    bool watch_lost = false;
    bool snapshot_truncated = false;
    bool history_truncated = false;
    bool incomplete = false;
    std::error_code error;
};

struct ArtifactHarvest {
    std::vector<HarvestedArtifact> files;
    std::vector<RootReport> roots;
    bool truncated = false;
    bool incomplete = false;
};

struct HarvestTiming {
    std::chrono::milliseconds initial_wait{20};
    std::chrono::milliseconds quiet_period{40};
    std::chrono::milliseconds maximum_wait{250};
};

class RunArtifactScope {
public:
    RunArtifactScope(RunArtifactScope&&) noexcept;
    RunArtifactScope& operator=(RunArtifactScope&&) noexcept;
    RunArtifactScope(const RunArtifactScope&) = delete;
    RunArtifactScope& operator=(const RunArtifactScope&) = delete;
    ~RunArtifactScope();

    static RunArtifactScope begin(std::string session_id,
                                  std::string invocation_id,
                                  std::filesystem::path cwd,
                                  std::filesystem::path config_dir);
    ArtifactHarvest finish();
};

void attach_run_artifacts(nlohmann::json& envelope, const ArtifactHarvest& harvest);

} // namespace media::llm::run
```

`RunTool::execute` holds a `RunArtifactScope` across spawn. `finish()` runs on success, failure, timeout, and cancel. Destruction releases subscriptions if `finish()` was not called.

Pass the invocation id explicitly alongside the session id. Session id comes from the existing thread-local capture id (`set_capture_session_id`). Parallel workers already install `ToolTaskContextGuard`.

---

## 7. Tests

Core tests (`tanit-cli test core fs-watch`, `_test_fs.cpp`):

| Test | Expected outcome |
|---|---|
| Create immediately after `Watch()` returns | Never missed |
| Start/stop 1,000 times | No leaked handles or threads |
| First read fails | `Watch()` returns false |
| Callback throws | No process termination |
| Directory removed mid-run | Watch loss reported |
| Forced overflow | Recovery or incomplete flag |
| Create a file in cwd during the scope | Harvested |
| Rewrite an existing file | Harvested when evidence permits |
| Write under allowlisted config output dir | Harvested |
| Write `run-*.stdout.txt` under `agent-temp/run` | Dropped |
| Write under `config_dir/logs` | Dropped |
| Write under `.git` or `node_modules` | Dropped |
| 70 new files | 64 kept, `truncated` |
| `Watch()` false | snapshot-diff still finds the new file |
| Two concurrent runs, different cwd | Both retain monitoring |
| Second run starts during first | First retains earlier events |
| Two sessions sharing config_dir | No private artifact crossover |
| cwd contains config_dir | Restrictive filters still apply |
| Junction points outside allowed root | Rejected |
| Atomic save through temporary rename | Final file collected |
| Temporary file created then removed | No artifact |
| Snapshot exceeds walk cap | No invented new files |
| Failed command producing partial output | Output retained |
| Empty session ID with concurrent callers | Independent collection |
| Event history exceeds capacity | Incomplete flag |
| Cached root deleted and recreated | Monitoring re-established |

Host checks:

- Win32: `llm tools-call --name run` envelope contains `results[].output_path`
- Loopback agent: scripted `run` that writes a file; tool result carries `output_path`
- xblox `shell` block: ledger snapshot lists the same paths after slice C

---

## 8. Limits that remain after slice B

- Files written outside cwd and the config allowlist
- User edits in those trees during the command (workspace-inferred attribution)
- Watcher overflow on a huge tree when no valid baseline exists
- Children that leave the Job Object through brokers
- Linux / macOS live watch until slice D
- Background `run` with `bind_to_parent = false` (agent captured runs keep the default bind)

---

## 9. Decisions already taken

- User space only. No ETW, USN volume handle, or minifilter in this plan.
- Reuse / extend `media::FileWatcher`. Do not generalize `FolderFsWatcher`. Skip `FileWatchSet` for now.
- Watch **cwd** and allowlisted **config_dir** subtrees first.
- Keep cwd as the Explorer / agent folder. No hidden per-invocation work directory.
- Chat harvest stays `results[].output_path`.
- Session-scoped immutable watch subscriptions, sequence-numbered event history, per-invocation cursors.
- Windows first slice uses watcher events. Snapshot-diff is the portable fallback and the overflow recovery path once a baseline exists.
- Config_dir uses an explicit allowlist. Discovery never extends grants.
- Adaptive settle replaces a mandatory 200 ms delay.
- Linux and macOS ship snapshot-diff first; native watchers follow on the same API.
- Notifications are evidence. The collector decides what becomes an artifact.

## Perspective

Exactly. I'd move the abstraction up one level and introduce a **typed agent event stream**, with artifacts as one event category.

That also changes my recommendation slightly. A lightweight event dispatcher is justified once the entire agent participates.

## 1. Architecture

```mermaid
flowchart TD
    A["Agent runtime"] --> E["Agent event dispatcher"]
    B["LLM providers"] --> E
    C["Tool execution"] --> E
    D["Artifact collector"] --> E
    X["xblox workflows"] --> E

    E --> F["SQLite journal"]
    E --> G["IPC / SSE"]
    E --> H["In-process subscribers"]

    F --> I["History and recovery"]
    G --> J["Android / Web / Remote"]
    H --> K["Desktop / CLI"]
```

Every producer uses the same emission contract. Consumers decide what to display, persist, aggregate or forward.

## 2. Event vocabulary

| Domain | Events |
|---|---|
| Session | `session.started`, `session.closed` |
| Turn | `turn.started`, `turn.completed`, `turn.failed`, `turn.cancelled` |
| Model | `model.started`, `model.delta`, `model.completed` |
| Context | `context.assembled`, `context.compacted` |
| Tool | `tool.queued`, `tool.started`, `tool.progress`, `tool.completed`, `tool.failed` |
| Process | `process.started`, `process.stdout`, `process.stderr`, `process.exited` |
| Artifact | `artifact.discovered`, `artifact.updated`, `artifact.removed` |
| Consent | `consent.requested`, `consent.resolved` |
| Memory | `memory.retrieved`, `memory.updated` |
| Usage | `usage.updated`, `usage.finalized` |
| Workflow | `workflow.started`, `step.started`, `step.completed` |
| Diagnostics | `warning`, `error`, `retry.scheduled` |

Include user-facing progress summaries where useful. Keep private model reasoning and sensitive internal context out of the stream.

## 3. Common event envelope

```cpp
namespace pm::events {

struct Context {
    std::string tenant_id;
    std::string account_id;
    std::string device_id;

    std::string session_id;
    std::string turn_id;
    std::string run_id;

    std::string operation_id;
    std::string parent_operation_id;
};

struct Header {
    std::string event_id;
    Context context;

    std::uint64_t sequence = 0;
    std::int64_t timestamp_ms = 0;

    std::uint16_t schema_version = 1;
};

}
```

The important addition is **operation hierarchy**.

A single turn can contain several parallel tools, nested workflows and subprocesses. Session and turn IDs alone cannot express that structure.

## 4. Typed C++ events

I'd avoid constructing JSON throughout the agent runtime.

```cpp
struct ToolStarted {
    std::string name;
    std::string description;
};

struct ToolProgress {
    std::uint64_t completed = 0;
    std::uint64_t total = 0;
    std::string message;
};

struct ToolCompleted {
    bool success;
    std::uint64_t duration_ms;
};

struct TextDelta {
    std::string text;
};

struct ArtifactsDiscovered {
    std::vector<Artifact> files;
    bool incomplete = false;
    bool truncated = false;
};
```

```cpp
using Payload = std::variant<
    TurnStarted,
    TurnCompleted,
    ToolStarted,
    ToolProgress,
    ToolCompleted,
    TextDelta,
    ArtifactsDiscovered,
    ConsentRequested,
    UsageUpdated,
    Error
>;

struct Event {
    Header header;
    Payload payload;
};

using Sink = std::function<void(const Event&)>;
```

Serialize at the SQLite, IPC or network boundary.

## 5. Make emission trivial

The runtime should expose a small emitter carrying immutable execution context and shared sequencing state.

```cpp
struct Emitter {
    Context context;
    Sink sink;
    std::shared_ptr<Sequence> sequence;
};
```

Usage throughout the codebase:

```cpp
emit(events, ToolStarted{
    .name = "run",
    .description = "Extracting audio"
});
```

```cpp
emit(events, ToolProgress{
    .completed = 42,
    .total = 100,
    .message = "Encoding audio"
});
```

```cpp
emit(events, ArtifactsDiscovered{
    .files = harvest.files,
    .incomplete = harvest.incomplete
});
```

```cpp
emit(events, ToolCompleted{
    .success = true,
    .duration_ms = 1832
});
```

Nested operations:

```cpp
auto child = child_emitter(events, invocation_id);

execute_tool(request, child);
```

No global current session. No dependency on UI, database or transport implementations.

## 6. Parallel execution becomes straightforward

```mermaid
flowchart TD
    T["Turn 42"] --> M["Model request"]
    M --> A["Tool A · Extract audio"]
    M --> B["Tool B · Read document"]
    A --> C["FFmpeg process"]
    C --> D["Audio artifact"]
    B --> E["Document result"]
    D --> F["Final model request"]
    E --> F
```

The resulting event stream might look like this:

| Seq | Operation | Event |
|---:|---|---|
| 1 | turn-42 | `turn.started` |
| 2 | model-1 | `model.started` |
| 3 | model-1 | `model.completed` |
| 4 | tool-A | `tool.started` |
| 5 | tool-B | `tool.started` |
| 6 | process-C | `process.started` |
| 7 | tool-B | `tool.completed` |
| 8 | tool-A | `tool.progress` |
| 9 | process-C | `process.exited` |
| 10 | tool-A | `artifact.discovered` |
| 11 | tool-A | `tool.completed` |
| 12 | model-2 | `model.started` |
| 13 | model-2 | `model.delta` |
| 14 | model-2 | `model.completed` |
| 15 | turn-42 | `turn.completed` |

Assign sequence numbers at the dispatcher’s serialization point, scoped to the session. An atomic counter alone does not guarantee delivery order across threads.

## 7. Persistence policy

**Do not persist every event.**

| Event | SQLite | Live delivery | Policy |
|---|---|---|---|
| Turn lifecycle | Yes | Yes | Durable |
| Tool lifecycle | Yes | Yes | Durable |
| Tool progress | Optional | Yes | Coalesce |
| Text delta | No | Yes | Batch |
| Completed message | Yes | Yes | Durable |
| Process stdout | Optional | Yes | Bounded |
| Artifact | Yes | Yes | Durable |
| Consent | Yes | Yes | Durable, redacted |
| Usage | Yes | Yes | Aggregate |
| Debug diagnostics | Optional | Optional | Bounded |

For example, an LLM generating 3,000 tokens should not require 3,000 SQLite inserts or 3,000 WebView2 messages.

I'd start with:

- Text batching every 20–40 ms.
- Progress updates at 5–10 Hz.
- Immediate lifecycle events.
- Batched SQLite transactions through the existing write queue.
- Bounded per-consumer queues.
- Explicit handling of dropped events and slow consumers.

## 8. SQLite becomes the agent journal

You already have the database abstraction and write queue planned.

A generic event table could look like:

```sql
CREATE TABLE agent_events (
    event_id            TEXT PRIMARY KEY,
    tenant_id           TEXT NOT NULL,
    account_id          TEXT NOT NULL,
    session_id          TEXT NOT NULL,
    turn_id             TEXT,
    run_id              TEXT,
    operation_id        TEXT,
    parent_operation_id TEXT,
    sequence            INTEGER NOT NULL,
    timestamp_ms        INTEGER NOT NULL,
    kind                TEXT NOT NULL,
    schema_version      INTEGER NOT NULL,
    payload             BLOB,

    UNIQUE (
        tenant_id,
        account_id,
        session_id,
        sequence
    )
);
```

Keep specialized tables for frequently queried entities:

- `sessions`
- `messages`
- `artifacts`
- `tool_runs`
- `usage`

The event journal provides chronology. Specialized tables provide efficient current-state queries. Allocate durable sequence numbers consistently across restarts and coordinate writers when multiple processes share a session.

I wouldn't commit to full event sourcing at this stage.

## 9. What this unlocks for Tanit

### Desktop activity panel

A single source for the live execution tree.

```text
Extracting and transcribing interview
  ✓ Located source video                  32 ms
  ✓ Extracted audio                     1.8 s
  ◉ Transcribing audio                    62%
  ○ Generating subtitles
  ○ Preparing summary

Files
  interview.wav                       42 MB
```

### Android

Start a task on the desktop, follow its progress on the phone, disconnect, reconnect and recover missed durable events.

### Web guest / SSE

```http
GET /v1/agent/events?session_id=...&after=142
```

Authorized clients can resume from their last durable cursor. Ephemeral progress can be restored from a current-state snapshot.

### CLI

```bash
tanit-cli agent run "Transcribe interview" --events jsonl
```

```jsonl
{"seq":1,"type":"turn.started"}
{"seq":2,"type":"tool.started","name":"ffmpeg"}
{"seq":3,"type":"tool.progress","percent":42}
{"seq":4,"type":"artifact.discovered","path":"audio.wav"}
{"seq":5,"type":"turn.completed"}
```

### Debugging and performance

You get the data necessary to measure:

- Time to first token.
- Context assembly duration.
- Model latency.
- Tool execution duration.
- Parallel tool overlap.
- Consent waiting time.
- Retry frequency.
- Artifact production.
- Token consumption and cost.

## 10. Keep commands separate from events

One architectural boundary I would insist on.

| Commands | Events |
|---|---|
| Cancel turn | Turn cancelled |
| Approve consent | Consent resolved |
| Start tool | Tool started |
| Retry operation | Retry scheduled |
| Pause workflow | Workflow paused |

Commands require authorization, validation and a result. Events describe something that happened.

An IPC subscriber must never gain execution authority simply by subscribing to events.

## 11. Suggested source structure

```text
packages/commons.cpp/src/events/
    event_context.hpp
    event_header.hpp
    event_sink.hpp
    event_dispatcher.hpp
    event_dispatcher.cpp

packages/llm.cpp/src/llm/events/
    agent_events.hpp
    agent_emitter.hpp
    agent_emitter.cpp
    agent_event_policy.hpp
    agent_event_json.cpp

packages/database.cpp/src/events/
    event_store.hpp
    event_store.cpp
    event_writer.cpp

packages/node.cpp/src/events/
    event_stream.hpp
    event_stream.cpp

src/ipc/
    agent_event_sink.cpp
```

Keep the generic machinery independent of LLM types. That allows recording, synchronization, indexing, media processing and xblox to reuse it later.

## 12. Migration order

| Phase | Change |
|---|---|
| 1 | Common context, typed events, emitter and dispatcher |
| 2 | Adapt existing agent callbacks and tool lifecycle |
| 3 | Integrate artifact collector |
| 4 | SQLite journal and recovery |
| 5 | IPC, WebView2 and Android consumers |
| 6 | SSE streaming and reconnect |
| 7 | Consolidate remaining legacy callbacks and ledgers |

**I'd introduce `pm::events` now.** Keep it small, typed, scoped and transport-independent.

No external message broker, no generic string-topic subscription framework, no mandatory database dependency. Just a common execution event contract that can eventually serve the entire Tanit runtime.

see higher level [architecture insight](./a2a.md)

