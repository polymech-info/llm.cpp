# Tanit | Local chat storage and end-to-end encrypted sync

Engineering handover · 31 December 2026 · Package architecture and phased plan for `database.cpp`, `encryption.cpp`, `vfs.cpp`, desktop, Android and the account service

**Goal** — A user can start a conversation offline on the desktop, continue on a phone and recover it on a replacement device. The operator of the sync service cannot decrypt the stored content, even with access to PostgreSQL, object storage and backups.

**First milestone** — Round-trip one conversation with a tool call and an artifact reference between two approved devices. Demonstrate that retries produce one copy, local context eviction leaves history intact and an account password reset alone cannot unlock the conversation.

**Delivery posture** — Build and verify the portable primitives, schemas, wire formats, and failure modes at the **package level** (`packages/database.cpp`, `packages/encryption.cpp`, `packages/vfs.cpp`) with standalone CLIs and `npm test` suites **before** touching `packages/llm.cpp`, Tanit desktop, Android, or the account service.

## 1. Assignment for the implementing agent

Verify all remaining `OPEN` entries against the repositories before touching host code. Entries marked `VERIFIED` below were inspected on 30–31 December 2026. Preserve existing public contracts where practical. Use synthetic fixtures only.

| Area | Trace or verify | Evidence and decision |
|---|---|---|
| Session persistence | Follow one completed turn from Android UI through JNI and native code, then repeat on desktop. Find file formats, sidecars, ID allocation, streaming checkpoints and concurrent writers. | VERIFIED (31 December 2026). Two stores share a session id. **Desktop UI transcript:** `ChatWebPanel_Sessions.cpp` RPC `saveChatSession` / `loadChatSession` / `listChatSessions` call `media::llm::chat_sessions::{save,load,list_meta}`. Default backend is `SecureStorage` with protection `Signed` (`chat_session_store.hpp`). URIs: `pm://session/<id>`, `pm://session-memory/<id>`, `pm://session-log/<id>__<log>`. Signed documents are plaintext JSON plus a signature (`secure_plaintext_allowed` is true for `Plain` and `Signed`). Encrypted mode writes `PMD1` secretbox blobs. Settings: `security.secureStorage.sessions`. Env: `PM_CHAT_SESSION_STORE` / `_ROOT` / `_PROTECTION` / `_MAX`. GPO never enables legacy files. Legacy files (`session_store_dir()/chat-web/<id>.json`) are test-only (`FEATURE_COMMAND_TEST`). `save()` load-merges `agent_task_id` and `agent_log_paths`. `chat_session_store.cpp` has no mutex. **Agent memory (both hosts):** `session_get_or_create` allocates or reuses an id; persist writes `{id,title,created_at,updated_at,memory_state,events}` through `persist_session_locked`. Secure backend stores that JSON as `pm://session-memory/<id>`; otherwise `<session_store_dir>/<id>.json`. In-process cache is `SessionStore` under one mutex. Mid-turn durability is `session_append_journal` (secure: `pm://session-log/<id>__journal`; files: `<id>.journal.jsonl`, cap 200). `session_append_turn` rings `events`. Default session dir is `get_config_dir()/sessions`, override `set_session_store_dir` or `PM_IMAGE_SESSION_DIR`. **Android:** JNI sets `profile/sessions`. `cmake/android-chat-features.cmake` compiles `FEATURE_SECURE_STORAGE=1` and links `secure_storage.cpp` + `secure_storage_linux.cpp` even though Gradle passes `-DFEATURE_SECURE_STORAGE=OFF`. Native persist therefore uses signed secure documents under `profile/sessions`. Kotlin `ChatSessions.ensure` still writes a stub `sessions/<id>.json`. UI bubbles live in `<id>.transcript.json` because native persist rewrites memory documents and would drop UI fields. `loadTranscript` falls back to `memory_state` `turn_pair` items. `ChatSessions.delete` removes `<id>.*` and `resources/documents/session-*`. **Stale CMake note:** `FEATURE_ENCRYPT_SESSIONS` still mentions PME1 `sessions.json`; no `src/` or `packages/llm.cpp` writer uses that option. Live PME1 is settings export (`pm_image_settings.cpp`). |
| Agent and context | Locate turn assembly, tool call/result matching, memory reduction, summaries, artifact extraction, replay and provider-specific payloads. Identify fields needed for faithful continuation. | VERIFIED (31 December 2026). Hosts call `run_turn` (`ChatWebPanel_Agent.cpp`, `pm_android_agent.cpp`). `session_load` fills `Turn.memory_state` and `recent_events`. `agent_factory.cpp` builds the provider thread: client `seed_chat_messages` win; otherwise `InjectRecentMessages` copies up to 4 `turn_pair`s / 6000 chars from `memory_state.items` (`recent_dialogue_messages` in `agent_context.cpp`). Newest assistant body may reload from the run log via `load_agent_final_text`. Tool loop matches `tool_calls[].id` to `tool` messages with `tool_call_id`; transcript keeps `responses_output_items` for the Responses API. After each tool result, `session_append_journal` records `{kind,tool,ok,output_paths,error}`. `MemoryFeature::on_finish` writes turn-pairs, artifacts and checkpoints into `memory_state.items` through `session_write_memory`. Desktop also `session_append_turn`s a compact `{user,assistant,tools,spoken,media_outputs}` event. Faithful continuation needs: session id, `memory_state.items` (turn_pair metadata `user`/`assistant`/`source_log`/`body_available`/`delegated_goal_only`), journal entries, run-log documents, UI transcript entries (desktop `entries[]` or Android `.transcript.json`), tool call ids, artifact locators, and planner/provider transcript fields. Import must never replay tools. |
| SQLite | Identify actual linked versions per target, JSON availability, database location, connection ownership, migration runner and threading model. | VERIFIED (31 December 2026). `packages/database.cpp` pins SQLite **3.51.3** amalgamation (`SQLITE_THREADSAFE=1`, FTS5, JSON1, WAL, foreign keys). `pm-database-lib` owns `RecordStore` (SQLite default, Memory differential backend), schema migrations, `WriteQueue` single-writer + RO WAL readers, and optional `PgSyncStore`. Host `CMakeLists.txt` does not yet `add_subdirectory(packages/database.cpp)`. Android NDK has not built this package. Chat history still lives in the JSON/secure-document stores above. |
| Identity and pairing | Trace the existing LAN pairing flow, pinned device identity, user verification, key storage and device removal. Check references to PME2, Ed25519 and libsodium against source. | VERIFIED for host mapping (31 December 2026). **LAN pairing** (`packages/server.cpp`) is TLS-fingerprint + ticket, distinct from vault `PMEH`/`PME2`. Desktop QR `tanit://pair?v=1&host&port&fp&secret&name`. Phone `LanPair` checks the pin in the TLS handshake before storing the secret. `confirm_pairing` writes `PeerRecord` (`lan/devices.json`: `tls_fp`, `token_sha256`, `PeerTrust::{Verifying,Paired,Revoked}`) with every capability off. Phone offer: `phone_lan_pair_offer`. Removal: `forget_peer` / `forget_revoked_device`. **Vault crypto** remains `packages/encryption.cpp` (`Identity`, `Handshake`, `SA-16` still Windows-only). **Local wrap:** Windows DPAPI/Hello in `secure_storage_win.cpp`. Android Keystore AES-GCM (`SecretCipher`, `aks:v1:`) wraps OAuth tokens and LAN keys only (`NativeSecure`, `pm_android_oauth_store.cpp`). Chat session documents on Android use `secure_storage_linux.cpp`, whose `wrap_local_secret` copies bytes unchanged. Real vault keys must fail closed on that wrapper. |
| Account service | Identify stable account subject, profile boundary, authorization middleware, account switching, PostgreSQL migrations, role privileges and deletion lifecycle. | PARTIALLY VERIFIED (31 December 2026). Tanit sign-in is OIDC device login against a Zitadel issuer (`pm_android_device_login.cpp`, `src/lib/zitadel_store.hpp`). Profile directory is the ownership boundary; CLI/desktop/server serialize session writes with `.zitadel-session.lock`. Pre-host sync auth is `pm-database pg serve --require-auth` (admin bearer, device tokens, optional `custom_verifier` for a Zitadel-style JWT). `packages/postgres` is a Supabase PostgREST client, not the chat-vault schema. pm-pics Postgres/RLS (`docs/migrate-rls.md`) is the CMS leaving Supabase, not Tanit chat vaults. Product account-service RLS, deletion lifecycle and vault tables remain H3. |
| Transfer and storage | Inspect existing sync journal, VFS, cloud home, resumable uploads and URL generation. Verify whether paths, hashes or previews reach the server. | PARTIALLY VERIFIED. `packages/vfs.cpp` (`pm-vfs-lib`, `pm-vfs-client`, `pm-vfs`) provides jailed mounts/binds, `open_read`, `write_stream`, `CommitGuard`, `operation_id`, and `pm::vfs::ops`. Artifact bytes stay on VFS; they are not stored in the chat-record database. P3 encryption hooks remain deferred. Cloud home and resumable HTTP URLs still OPEN for H3. |
| AI and diagnostics | Trace direct provider, proxy, remote agent, telemetry, crash reporting, HTTP logging, device backup and export paths. | PARTIALLY VERIFIED (31 December 2026). Turns go to the configured provider `base_url` (direct or Tanit login router). Desktop and Android persist a per-run agent log (`persist_agent_run_log`): secure backend stores `pm://session-log/...`; Android file fallback is `profile/logs/agent-<session>-<stamp>.json`. Android also logs truncated tool names and payloads to logcat (`pm-chat`). Session journals and memory documents hold user/assistant text. Settings export can write PME1 on Windows. A full privacy audit of HTTP logs, crash dumps, backups and export remains H4. Cloud inference can read any plaintext request it handles. |
| Build and tests | Record exact native, Android and server build/test commands, CI targets and fixture locations. | VERIFIED (31 December 2026). Package commands: `npm run build:cpp:database` / `npm run test:pm-database` (includes `npm run test:pg` when Postgres is available); `npm run build:cpp:encryption` / `npm run test:pm-encryption` (includes `vault-sync-pg`); `npm run build:cpp:vfs` / `npm run test:pm-vfs`. Host tanit/Android builds stay out of this track unless asked. `pm-database-lib` is not linked into the host yet. |

Return a small implementation plan mapped to these findings. Flag any design change that alters who can decrypt data. Do not silently downgrade encryption when an integration is missing.

## 1b. H0 host map, threat notes and H1 plan

Inspected 31 December 2026. Host code is unchanged. P3 VFS encryption hooks stay deferred: file bytes remain on VFS, with their own artifact sync.

### Current writers (one completed turn)

```text
Desktop
  Chat UI  → saveChatSession → chat_sessions::save → pm://session/<id>   (Signed JSON by default)
  Agent    → run_turn → MemoryFeature → session_write_memory → pm://session-memory/<id>
           → session_append_journal / persist_agent_run_log → pm://session-log/<id>__…
Android
  NativeChat → jni sets profile/sessions → run_turn → same agent memory/journal/log path
             (FEATURE_SECURE_STORAGE=1, linux wrap is pass-through)
  Kotlin UI → ChatSessions.saveTranscript → sessions/<id>.transcript.json
             ChatSessions.ensure         → stub sessions/<id>.json
```

H1 must import every one of those documents. A desktop `pm://session/<id>` transcript is not the Android `.transcript.json`, and neither is the agent `memory_state`.

### Who can currently read chat content

| Store | At rest today | Who can read |
|---|---|---|
| Desktop session/memory/log, protection `Signed` (default) | Signed plaintext JSON | Anyone who can read the profile directory |
| Desktop protection `Encrypted` | `PMD1` secretbox; key wrapped with DPAPI/Hello | The Windows user profile that can unwrap the local key |
| Android session documents | Signed JSON; `wrap_local_secret` is a no-op | Anyone who can read app-private storage, including a backup of that tree |
| Android UI transcript / stub JSON | Plain files under `profile/sessions` | Same as above |
| Android OAuth / LAN secrets | Keystore `aks:v1:` | This device’s Keystore |
| Pre-host PG sync (`pm-database`) | Optional vault codec; server stores opaque payloads | Package tests only; host not wired |

Moving chat into SQLite without raising protection would keep the same readers. Enabling cloud sync of today’s default `Signed` documents would put titles and turns on the server in the clear. H1 local store may stay local-only; H2 must wrap vault keys with DPAPI/Hello and Android Keystore and fail closed on the Linux pass-through. Do not treat LAN pairing (`tls_fp` + ticket) as vault-device approval.

### H1 plan (gated; do not start until this map is accepted)

1. Add chat domain tables in `packages/llm.cpp` over `pm-database-lib` (sessions, turns, tool exchanges, artifact locators, memories, local projections). Keep `pm-database-lib` crypto-free.
2. Staging importer, originals untouched: desktop secure documents (`pm://session`, `session-memory`, `session-log`, artifacts), leftover `chat-web/*.json`, Android `sessions/<id>.json`, `<id>.transcript.json`, journals, `resources/documents/session-*`, and run logs. Preserve existing ids. Repeat import for idempotency.
3. Dual-read behind a flag. One active writer. Context fixtures: same `memory_state` + budget must rebuild the same recent-message list as `recent_dialogue_messages`.
4. Tool-result allowlist/redactor before any record is eligible for later sync. Import never executes tools.
5. Leave VFS artifact bytes where they are. Store locators only.

Unknowns that stay OPEN: product choice of default at-rest protection after H1; Android Keystore wrap for vault keys (H2); live account-service RLS (H3); cloud blob URLs (H3, after P3); H4 log/export audit.

## 1c. First consumer: `chat_session_store` SQLite-only

Inspected and started 31 December 2026. The public `media::llm::chat_sessions` API stays the host contract. Desktop UI, JNI, and the security CLI keep calling `save` / `load` / `list_meta` / memory and log document helpers. Filesystem and secure-document session adapters are gone. SQLite is mandatory. Android `ChatSessions` lists, loads, saves, and deletes through JNI into that same store. Global user facts live in the reserved memory document `m.global`. `list_session_memory_ids` omits that id so it does not appear as a chat. Pins, last-id, and the schedule index stay small profile files.

### Why the old store was unsafe to extend

One session id was written by several independent layouts:

| Writer | SecureStorage (default) | Legacy / non-secure branch |
|---|---|---|
| UI transcript | `pm://session/<id>` | `session_store_dir()/chat-web/<id>.json` |
| Agent memory | `pm://session-memory/<id>` | `<session_store_dir>/<id>.json` written by `agent_memory.cpp` |
| Journal | `pm://session-log/<id>__journal` | `<id>.journal.jsonl` appended by `agent_memory.cpp` |
| Run log | `pm://session-log/<id>__<log>` | runner `opts.log_path` written by `agent_runner_log.cpp` |
| Snapshots | `pm://session-log/snapshots__<name>` | `<config>/snapshots/<name>.json` |

Memory and log document APIs refused every non-secure backend (`"secure session storage is not active"`). Call sites branched on `using_secure_storage()` and wrote files themselves. A SQLite option added on top of that split would have created a third writer.

### Interface

`packages/llm.cpp/src/llm/session_document_store.hpp` owns the backend contract:

- `SessionDocumentKind::{Transcript,Memory,Log}`
- `SessionDocumentKey { kind, session_id, log_id }`
- `SessionDocumentStore::{load,save,remove,list_ids,remove_session}`

Missing documents set `found=false` and succeed. Corrupt documents fail so persist cannot replace them with an empty session. Callers pass sanitized ids. The store owns paths, `pm://` URIs, and SQLite record ids.

Implementations:

| Backend | Class | Token | Default |
|---|---|---|---|
| Local SQLite over `pm::database::RecordStore` | `SqliteSessionStore` | `sqlite` | yes, only backend |

Stale settings or env tokens cannot select files or secure documents. GPO keeps SQLite and may still raise protection. Default protection is `Plain`. Encryption stays optional; requesting `encrypted` fails closed until a PayloadCodec is wired. SQLite writes are local-only (`queue_sync=false`). Artifact bytes stay on VFS. Export writes readable JSON under `<config-dir>/sessions_raw` by default. An existing `<id>` folder is replaced. CLI: `npm run export`, or `tanit-cli llm export [--id <id>] [--out <dir>]`. Extra flags: `npm run export -- --id <id>`. Chat search reads the same SQLite documents: `search_sessions` matches transcripts, memory, and logs, including tool-created file names. Hosts expose it as RPC `searchChatSessions` and `GET /v1/chat/sessions/search`. Artifact search matches filenames from the persisted xblox / CLI MRU and chat session file, image, and `resultPaths` rows: RPC `searchChatArtifacts` and `GET /v1/chat/artifacts/search`.

### Build and sync boundary

Desktop and Android compile `pm-database-lib` with `PM_DATABASE_BACKEND_POSTGRES=OFF`. Those hosts keep `chat-sessions.sqlite` and talk to a sync service over the HTTP server API. Clients do not link libpq and do not open PostgreSQL.

PostgreSQL is a server-side store behind that API. `PgSyncStore` stays in the standalone `pm-database` package CLI (`pm-database pg serve`) and in a later in-process agent backend that runs on the server. Host `CMakeLists.txt`, `cmake/android-agent.cmake`, and `packages/llm.cpp/tests/session-store` force the Postgres backend off.

SQLite mapping, account `local`, vault `chat`:

| Document | collection | record_id | parent_id |
|---|---|---|---|
| Transcript | `session` | `t.<session>` | session id |
| Memory | `session-memory` | `m.<session>` | session id |
| Global memory | `session-memory` | `m.global` | `global` |
| Log | `session-log` | `l.<session>__<log>` | session id |

`RecordStore` keys rows by `(account_id, vault_id, record_id)`, so transcript and memory cannot share the bare session id. Database file: `<root>/chat-sessions.sqlite`.

### Cleanup landed

- `agent_memory.cpp` persist, load, journal, list, delete, and snapshots always go through `chat_sessions` document APIs.
- `agent_runner_log.cpp` always `save_session_log_document`. Legacy files still also write `opts.log_path` so existing fallback readers keep working until import.
- `try_list_secure_memory_ids` lists memory ids for every backend. `list_session_memory_ids` is the new name. Both omit the reserved global-memory id.
- `memory_write` / `memory_read` with `scope=global` load and save `m.global` through `load_global_memory_document` / `save_global_memory_document`.
- `chat_session_store.cpp` serializes document access with one recursive mutex.
- `seed_from_agent_session` copies agent memory through `save_session_memory_document`.

### Tests

Standalone backends, no tanit build:

```text
node packages/database.cpp/scripts/cmake.mjs -S packages/llm.cpp/tests/session-store -B packages/llm.cpp/tests/session-store/build -G Ninja
node packages/database.cpp/scripts/cmake.mjs --build packages/llm.cpp/tests/session-store/build --target pm-llm-session-store-test
packages/llm.cpp/tests/session-store/build/pm-llm-session-store-test.exe
```

31 December 2026: SQLite round-trip transcript, memory, journal, list, missing load, dump, and `remove_session`. Host `npm run test:secure-storage` covers the sqlite session-store suite. Android JNI `nativeListChatSessions` / `nativeLoadChatSession` / `nativeSaveChatSession` / `nativeLoadChatSessionMemory` pin `profile/sessions` and call the same C++ store. Kotlin `ChatSessions` no longer writes `sessions/<id>.json` or `<id>.transcript.json`. Device coverage is `AgentNativeInstrumentedTest#sessionStore_sqliteRoundTrip` (`node android/tanit/scripts/run-android-tests.cjs session-store`). 31 December 2026 emulator: session-store, smoke, and `ScheduleHostTest` passed against the SQLite store.

### Todos

- [x] Map current filesystem and secure-storage writers.
- [x] Define `SessionDocumentStore` and keep the public `chat_sessions` API.
- [x] Make memory/log/journal/list/delete work on the filesystem backend.
- [x] Route `agent_memory` and run-log persist through the store.
- [x] Implement `SqliteSessionStore` over `RecordStore` with sync off.
- [x] Standalone SQLite tests, including dump.
- [x] Link `pm-database-lib` into host, security, and Android CMake and compile `sqlite_session_store.cpp` (`PM_LLM_WITH_DATABASE`).
- [x] Rebuild host/security and run `session-store` CLI probes for the sqlite backend.
- [x] Android Kotlin `ChatSessions` reads and writes through the shared C++ store.
- [ ] Optional PayloadCodec for SQLite session documents.
- [ ] Normalized chat tables (turns, tool exchanges, artifact locators) after the document store is the only writer.
- [ ] Raise at-rest protection before any SQLite payload is eligible for sync. Do not upload default `Signed` JSON in the clear.
- [ ] Context fixtures: same `memory_state` + budget rebuilds the same recent-message list.

H1 document storage can stay local-only. Encryption, Keystore wrap, account sync, compression, and key rotation stay on the later H2–H4 list. JSON export writes the stored documents under `sessions_raw`. Markdown export stays on the radar list.

## 1a. Package architecture and dependency boundaries

All new portable code follows the PolyMech package rules (`.cursor/skills/extract-package/SKILL.md` and `reference.md`): static library `pm-<name>-lib`, standalone test CLI `pm-<name>` (top-level project only), JSON on stdout (exit `0` ok, `1` error, `2` usage), `npm test` green inside the package before wiring any host target, and strictly **one-way** sibling dependencies.

```text
                Tanit Desktop / Android JNI / Account Service  (Phase H1+)
                                      |
                        packages/llm.cpp  (chat domain: turns, tools, budgets, importer)
                       /              |               \
    packages/database.cpp     packages/vfs.cpp      packages/encryption.cpp
    (pm-database-lib)         (pm-vfs-lib)          (pm-encryption-lib)
    SQLite + migrations       jailed mounts +       vault keys + record envelopes +
    + opaque sync tables      opt-in pre/post       recovery kit + secretstream +
          |                   crypto hooks          in-process sync/fault harness
          |                   (optional adapter)          |
          +----------------------+------------------------+
                                 |
                    packages/commons.cpp (optional under host: pm-commons-lib)
                    paths, atomic_write, clocks, IDs, secure_storage (DPAPI/Hello on Win32)
```

### Package ownership and sibling rules

- **`packages/commons.cpp` (`pm-commons-lib`)** — Shared primitives (`media::fs::atomic_write`, paths, IDs, clocks, `pm::storage::wrap_local_secret` / `unwrap_local_secret`). On Windows, `secure_storage_win.cpp` already wraps secrets with DPAPI or Windows Hello TPM (`MockWindowsHello` for tests). On Linux/POSIX, `secure_storage_linux.cpp` is currently pass-through — real vault code must explicitly reject non-secure wrappers rather than silently storing unwrapped vault keys. `packages/win32` (`pm-win32-lib`) stays scoped to Win32 UIA/clipboard/shell and is not a crypto or database dependency.
- **`packages/encryption.cpp` (`pm-encryption-lib`, `pm-encryption`)** — Remains below `database.cpp`, `vfs.cpp`, `llm.cpp`, and hosts; links **no sibling** in standalone builds (only `libsodium`, optional `pm-commons-lib` under a host). Owns all cryptographic protocol logic over **opaque byte spans**:
  - `VaultKey` / independent epoch keyring (no key derivation from a compromised epoch; purpose separation for records vs. file-key wrapping; historical epoch retention).
  - Canonical binary **sync record envelope** (`upsert` / `tombstone`, XChaCha20-Poly1305 with random 24-byte nonce, client-only AAD separate from server `server_revision`/`cursor`, strict bounded parser).
  - **Recovery kit** generation, local verification, and authenticated `VaultRecoveryPackage` wrap/unwrap.
  - **Streaming artifact crypto** (`crypto_secretstream_xchacha20poly1305` with mandatory `FINAL` tag verification) + encrypted artifact manifest wrapping (kept separate from `FileOffer`/`PMFO`, whose manifest is cleartext).
  - **Verified device vault-key transfer** reusing existing `Identity`, `pm::room` pairing (`PairOffer`/`PairAccept`/`Fingerprint`), and `Handshake`/`SecureChannel` (`PMEH`/`PME2`) with chat-sync-only capability scope.
  - **Test-only in-process harnesses** inside `pm-encryption`: in-memory sync server stand-in (mirroring `pm::room::Broker`), hostile server / faulting store injectors, synthetic-marker leak oracle, KAT vectors (`tests/vectors/kat.v1.json`), and parser fuzzing (`pm-encryption fuzz`).
- **`packages/database.cpp` (`pm-database-lib`, `pm-database`)** — Fresh standalone PolyMech package; links **no sibling** in standalone builds (links `pm-commons-lib` only if embedded under a host that provides it, never `encryption.cpp` or `llm.cpp`). Owns:
  - Pinned SQLite amalgamation (≥ 3.45) compiled with deterministic flags (`FTS5`, `JSON1`/`JSONB`, `WAL`, `FOREIGN_KEYS`, `TEMP_STORE=MEMORY`, `THREADSAFE=1`) across Windows, Linux, and Android NDK.
  - Small typed C++20 RAII surface (`Database`, `Transaction`, `Statement`, `Error` with `operator bool` true on failure matching `pm-vfs`/`pm-commons`, no exceptions across the API).
  - Versioned forward-only migration runner, schema checksum/version checks, integrity check, backup/checkpoint helpers, and explicit connection/locking policy.
  - **Generic encrypted-sync persistence tables** (opaque `record_id`, `vault_id`, `key_epoch`, `server_revision`, `local_state`, `outbox` pending operations, `sync_cursor`, `tombstones`, and `account_scope` partitioning) so atomic write+outbox, atomic pull-page+cursor, crash-rollback, and cross-account isolation are tested at package level without any `llm.cpp` dependency.
  - Synthetic benchmark CLI subcommand (`pm-database bench`) comparing UTF-8 JSON text vs. JSONB and printing `EXPLAIN QUERY PLAN` output on synthetic large sessions.
  - Domain-specific chat tables (`sessions`, `turns`, `tool_exchanges`, `artifacts`, `memories`, local context projections) may live as an optional schema module or in `packages/llm.cpp` once P1–P4 pass, keeping `pm-database-lib` reusable by non-LLM features too.
- **`packages/vfs.cpp` (`pm-vfs-lib`, `pm-vfs-client`, `pm-vfs`)** — Continues to own jailed mounts/binds, streaming `open_read`/`write_stream`, `CommitGuard`, `operation_id`, and transfer tasks. Adds **opt-in pre/post operation hooks** (e.g., `ByteTransform` / streaming filter callbacks on write/read/stage) so:
  - Default builds of `pm-vfs-lib` remain zero-crypto and keep no hard link to `pm-encryption-lib` or `libsodium`.
  - Opt-in callers (and a `pm-vfs` test profile / adapter, e.g. `PM_VFS_WITH_ENCRYPTION=ON` on the CLI or a small composition helper) attach pre-write encryption (`secretstream` + random object naming + staging temp file) and post-read decryption (`FINAL` tag verification before atomic `publish_local`, discarding truncated/tampered downloads).
- **`packages/llm.cpp`, Tanit desktop, Android, Account Service (deferred to Phase H1+)** — Own turn/tool/artifact/memory domain mapping, tool-result allowlisting and secret redaction, local-only privacy inheritance, branch/merge conflict UI, OS keystore adapters (Android Keystore, Windows DPAPI/Hello via `commons.cpp`), and PostgreSQL + RLS sync endpoints.

### Boundary invariants across packages

1. `encryption.cpp` never parses SQLite, JSON chat payloads, filenames, or HTTP account routes — bytes in, authenticated bytes out.
2. `database.cpp` never holds plaintext keys or runs crypto — it persists opaque envelopes, local plaintext projections (owned by the caller), and transactional sync metadata.
3. `vfs.cpp` never owns key management or trust policy — its opt-in pre/post hook only transforms streams at the storage boundary and fails closed (refusing to publish) when a hook returns an error.
4. No package copies another sibling's implementation; cross-package end-to-end tests compose `pm-database-lib`, `pm-encryption-lib`, and `pm-vfs-lib` inside a dedicated package-level integration harness before touching Tanit or Android.

## 2. Boundaries and defaults

- Keep local-only use available without an account. Offer encrypted sync when the user enables cloud sync. Ask which existing sessions to include before the first upload.
- Keep a separate local store or strictly scoped partition, keys, outbox and cursor for each account. Never attach anonymous history to a newly signed-in account automatically.
- Treat session privacy as an inherited rule for turns, extracted memories, artifacts, thumbnails and summaries. A local-only source must stay out of shared derived records.
- Run search, context selection, artifact extraction and embedding generation locally by default. Server-side semantic search over private data is outside v1.
- The server can observe account membership, device activity, opaque record IDs, approximate sizes, timing, revisions and deletions. Keep titles, filenames, tool names, content, parent links and embeddings inside encryption.
- Cloud inference has a separate boundary. A proxy or model provider handling a plaintext request can read that request. Show the destination before sending private context. Do not claim that E2EE protects provider processing, unlocked endpoints or malicious client updates.

## 3. Local data model

Use SQLite as the working store. Keep the existing JSON structures where they carry information the agent needs. Extract frequently queried fields during ingestion, in the same transaction. Avoid parsing full transcripts just to decide what fits the model budget.

| Local entity | Suggested fields and behavior |
|---|---|
| Session | Stable client-generated ID, title, archive state, privacy policy and current branch selection |
| Turn | Stable ID, session ID, parent ID, role, kind, completion state, local ordering key, timestamp and versioned payload |
| Tool exchange | Stable call ID, originating turn, result link, state and sanitized replay representation. Preserve multiple calls per turn. |
| Artifact | Opaque ID, source turn or call, local locator, display name, MIME type, size, availability and encrypted object reference |
| Memory or summary | Stable ID, scope, source IDs, source version, provenance and supersession state |
| Local projections | Search index, model/tokenizer-specific token counts, context budget, eviction choices and download cache |
| Sync state | Record revision, pending operations, account cursor, key epoch and verified device state |

Proposed indexes cover session plus local ordering, parent ID, tool call ID and artifact source. Measure the actual context query with EXPLAIN QUERY PLAN. Load metadata first, walk the selected branch, keep tool calls and results together, then fetch the chosen payloads. A device-local sequence cannot establish cross-device history.

SQLite JSONB requires SQLite 3.45 or newer. Check the actual runtime on both platforms. Start with UTF-8 JSON text when native code primarily consumes text. Benchmark JSONB where SQLite repeatedly reads JSON paths. Preserve exact provider bytes when required. Never exchange SQLite JSONB as PostgreSQL JSONB.

**Three independent operations**

1. Evicting a turn from the prompt only changes local context selection.
2. Freeing a local cached artifact only removes a verified, recoverable local copy.
3. Deleting synced history creates an explicit authenticated deletion and applies the defined policy to dependent memories, files and summaries.

Keep manual SQL and a small typed C++ interface for the first tables. Consider generating repetitive CRUD after the access patterns stabilize. The server needs no separate relational model for each encrypted entity.

## 4. Key ownership and recovery

Use a reviewed key-management implementation. The following defines required behavior, not a complete cryptographic protocol. Document the chosen library, wire format, trust anchors and recovery tests before enabling real accounts.

| Material | Lifecycle |
|---|---|
| Device identity | Each installation owns its private credentials. Verify the existing pairing identity and its allowed uses. Keep signing, transport and storage keys separate. |
| Vault key | First trusted device generates a random 256-bit secret. Protect it locally with a device-bound wrapping mechanism. Investigate Android Keystore and Windows user-scoped DPAPI. |
| Content keys | Separate keys by purpose and epoch using a supported library mechanism. Use independent random file keys wrapped for the vault. |
| Recovery secret | Generate independently on the client. Give the user a recovery kit and verify it locally. Store only an authenticated encrypted copy of the vault key on the server. |

### Enroll and restore

1. On first enrollment, bind the vault to the authenticated account and establish the first trusted device. A missing local key must never trigger automatic replacement of an existing vault.
2. A new device signs in and requests approval. The existing trusted device verifies the requesting key through an authenticated pairing step such as a verified QR exchange. Show account and device details. A server-supplied device list alone cannot authorize key release.
3. After explicit approval, transfer the vault material through the verified encrypted channel. The new device protects it locally and verifies a known record before reporting success. Approval for chat sync must not grant remote control or folder access.
4. Without a trusted device, restore locally using the recovery secret and encrypted recovery package. Account login and password reset alone cannot recover the key. Never send the recovery secret to the API, logs or analytics.
5. Loss of every trusted device and recovery secret means permanent loss of access. Offer a clearly destructive, separately confirmed new-vault flow. Preserve the old vault until the user explicitly authorizes its removal.

### Revoke and rotate

Remove server access and refresh credentials for a revoked device. Generate fresh independent key material for future writes and distribute it only to remaining verified devices. Incrementing a version under a compromised root key is insufficient. Update recovery material and define how retained devices access historical epochs. Reject stale-epoch uploads and reconcile pending edits after reauthorization. Previously copied plaintext or keys cannot be recalled.

Document the policy for a lost recovery kit, offline devices, concurrent device approvals and interrupted rotation. A short PIN alone is unsuitable as the cloud recovery secret.

## 5. Encrypted records and files

Use one independently encrypted record per completed turn, session change, durable memory or artifact manifest. Checkpoint partial output locally. Sync a completed logical operation once. Do not transmit each streamed token.

**Proposed envelope**

| Visible field | Purpose |
|---|---|
| vault_id, record_id, operation_id | Opaque random identifiers for scope, entity and retry |
| format_version, key_epoch | Decoder selection and key lookup |
| base_revision, action | Optimistic concurrency and authenticated operation, including deletion |
| nonce, ciphertext_with_tag | Encrypted versioned payload |
| server_revision, cursor | Server-assigned ordering after acceptance |

Use libsodium XChaCha20-Poly1305 with a fresh random 24-byte nonce for each new encryption. Store the authentication tag with the ciphertext. Retry the exact saved envelope. Authenticate the stable account/vault binding, record and operation IDs, format, epoch, action and base revision with a documented unambiguous encoding. Server-assigned fields are unavailable at encryption time. Keep them separate from client-authenticated fields.

Verify before applying any content or deletion. Reject unknown critical formats without overwriting local data. Record authentication alone cannot prove freshness or completeness. Persist known revisions and flag regressions. Document residual rollback or omission risk on fresh installs and obtain protocol review before claiming protection against a malicious sync service.

**Artifacts** — Encrypt large files on the client using a streaming library such as libsodium secretstream. Require a verified final tag before publishing a local file. Use random object names. Keep the filename, file key, integrity information and source links inside the encrypted manifest. Upload the encrypted object first, then publish the manifest. Handle abandoned uploads and interrupted downloads. Exclude plaintext thumbnails, server-generated previews and public sharing links from this path.

**Tool results** — Apply an explicit allowlist before serialization. Redact credentials, environment secrets and unrelated file bodies, including duplicates nested inside provider JSON. When content is withheld, preserve the call association and an explicit unavailable marker. Exclude incomplete exchanges from model replay when necessary. Importing history must never execute tools.

## 6. PostgreSQL and synchronization

Keep the user profile as the ownership boundary. Store opaque records in related tables rather than a single growing profile document. Continue using TLS and authenticated requests. Resolve the owner from the authenticated principal and validate vault membership for every operation, including blob access. Use a restricted database role with row-level security as defense in depth. Test connection-pool reuse across accounts.

| Proposed server relation | Responsibility |
|---|---|
| vaults | Owner, opaque vault ID, current epoch, change counter and retention boundary |
| vault_devices | Approved public device identities and revocation state. Client verification remains required. |
| vault_recovery | Versioned encrypted recovery package |
| sync_records | Latest envelope or authenticated tombstone per vault and record |
| sync_changes | Ordered changes referencing immutable revisions, retained for incremental reads |
| sync_operations | Unique vault and operation ID, request digest and original acknowledgement for retries |

**Write path**

1. Save a local mutation and its pending operation atomically. If the key is locked, preserve a pending marker tied to the exact local version. Only a sealed envelope may enter the network queue.
2. Push a bounded batch through the account API. Reuse an existing transport if suitable. The server checks authorization, size, epoch and operation identity. A repeated identical operation returns its original result. Reject reuse with different bytes.
3. For an initial implementation, serialize writes per vault by locking its counter row inside the PostgreSQL transaction. Check the current record revision, allocate the next change position, write the envelope, log and acknowledgement, then commit together. Do not use device timestamps or a bare sequence as a commit-order cursor.
4. Clear only the acknowledged local operation. Preserve newer local edits and serialize pending mutations of the same record. A push acknowledgement must not advance the pull cursor past unseen changes.

**Read path**

1. Pull bounded pages after the last committed account cursor. Authenticate and decrypt locally. Apply records, projections and the cursor in one SQLite transaction. Prevent imported changes from entering the outbox again.
2. Leave the cursor unchanged on authentication failure or unsupported required formats. Surface a recoverable error. A locked device can defer processing.
3. For a new device or expired cursor, bootstrap a consistent snapshot at a known watermark, then pull later changes. Preserve unsent edits separately. Never treat absent records in a partial page as deletions.

**Conflict rules**

- Preserve concurrent child turns as branches. Corrections create new versions. Never discard a completed reply solely because another device wrote first.
- Send mutable metadata with its base revision. On conflict, decrypt both versions locally, merge independent fields or present a choice. The server cannot merge encrypted fields.
- Reject stale edits to tombstoned records. After retention expires require a fresh snapshot and reconcile old updates as conflicts. Never convert an outdated update into a new insertion.
- Since parent links are encrypted, clients enforce session deletion across children. Suppress late descendants of deleted sessions and reconcile them before display. Define handling for shared artifacts, indexes, backups and any surviving independent memories.

## 7. Delivery sequence

Work proceeds **package-first**: scaffold and pass standalone `npm test` suites across `database.cpp`, `encryption.cpp`, and `vfs.cpp` (Phases P1–P4) before modifying `packages/llm.cpp`, Tanit desktop, Android, or the account service (Phases H1–H4).

### Package-level scaffolding and testing (zero host edits)

| Stage | Package(s) | Deliverable | Exit condition |
|---|---|---|---|
| P1. Database package scaffold | `packages/database.cpp` | PolyMech package layout (`CMakeLists.txt`, `CMakePresets.json`, `package.json`, `scripts/`, `pm-database-lib`, `pm-database` CLI, root `package.json` aliases). Pinned SQLite ≥ 3.45 amalgamation, RAII C++20 API, migration runner, WAL/integrity checks, generic opaque sync-replica/outbox/cursor/tombstone tables, and synthetic JSON vs. JSONB `bench` subcommand. | `npm run build:cpp:database` and `npm run test:pm-database` pass on Windows; atomic write+outbox, atomic pull-page+cursor, crash-rollback, account partitioning, and `EXPLAIN QUERY PLAN` fixtures pass. |
| P2. Vault crypto & sync harness | `packages/encryption.cpp` | `VaultKey` / independent epoch keyring, canonical sync record envelope (`upsert`/`tombstone`, client-only AAD), recovery kit + `VaultRecoveryPackage`, `crypto_secretstream` streaming artifact + encrypted manifest, device-approval vault transfer over existing pairing/`Handshake`, in-memory sync server stand-in + hostile fault modes, synthetic-marker leak oracle, KAT vectors (`kat.v1.json`), and parser fuzzing. | `npm run build:cpp:encryption` and `npm run test:pm-encryption` pass; two simulated devices round-trip records and artifacts, unapproved/revoked devices fail, wrong recovery secret leaves state unchanged, dropped-ack retries deduplicate, and zero synthetic markers leak. |
| P3. Opt-in VFS encryption hooks | `packages/vfs.cpp` | Narrow pre-write / post-read byte-stream transform hook on `Store` / artifact staging (default build stays zero-crypto). Opt-in test adapter wiring `encryption.cpp` `secretstream` + random object naming + mandatory `FINAL` tag verification before `publish_local`. | Deferred. Chat records do not store file bytes; artifact sync stays on VFS. |
| P4. Cross-package round-trip | `database.cpp` + `encryption.cpp` + `vfs.cpp` | Package-level integration driver composing two real SQLite files (`pm-database-lib`), real vault envelopes (`pm-encryption-lib`), and HTTP/PostgreSQL. VFS artifact mounts remain deferred with P3. | Record path: `vault-sync` / `vault-sync-pg` and `pm-database pg selftest` cover two-device records, recovery, revoke/epoch, auth and HTTP restart. Artifact/`secretstream` VFS round-trip stays with P3. |

### Host and service integration (gated on P1–P4 green)

| Stage | Deliverable | Exit condition |
|---|---|---|
| H0. Map host internals | Complete remaining `OPEN` rows in Section 1 (`llm.cpp` turns/tools, `server.cpp` pairing, Android Keystore, account service Postgres/RLS, diagnostics) and threat model. | Done 31 December 2026: Section 1 and Section 1b. Remaining OPEN items are H2–H4 (NDK crypto, account RLS, cloud URLs, log audit). |
| H1. Local chat store (`llm.cpp`) | Chat domain tables/migrations over `pm-database-lib`, tool-result allowlist/redactor, local-only privacy propagation, and resumable staging importer behind a flag. | Existing history opens offline and context construction matches fixtures on Windows and Android. |
| H2. Platform trust & NDK | Configure `database.cpp` + `encryption.cpp` (`SA-16`) on Android NDK + Linux; wire Windows DPAPI/Hello (`commons.cpp/src/storage/secure_storage_win.cpp`) and Android Keystore; fail closed on non-secure wrappers. | Windows and Android pass identical KAT vectors, read each other's encrypted test records, and reject unapproved clients. |
| H3. Account service & incremental sync | HTTP server API for desktop and Android clients. PostgreSQL tables, RLS, and per-vault write serialization stay on the server. Resumable encrypted blob upload and the outbox/cursor worker run over that API. | Offline desktop + phone edits converge under retries, concurrent branches, cursor expiry, and restarts. |
| H4. Release gates | Revocation/rotation UX, retention policy, privacy/log audit, independent protocol review (`SA-15`), user-facing recovery kit instructions. | All Section 8 acceptance items checked and recorded; cloud sync enabled only after sign-off. |

**Migration and rollback** — Import files and sidecars into a staging database. Preserve existing stable IDs or persist an old-to-new mapping. Validate counts, parent links, tool associations, attachments and reconstructed prompts. Quarantine malformed entries with redacted diagnostics. Repeat the import to prove idempotency. Keep originals untouched during validation. Document how to export post-cutover changes before rolling back. Avoid two independent active writers. Existing plaintext exports and backups need their own retention decision.

**Performance check** — Start with synthetic large-session benchmarks inside `pm-database bench` (P1) comparing UTF-8 JSON text vs. JSONB and verifying `EXPLAIN QUERY PLAN`. Once H1 lands, compare the current implementation with SQLite on the same Windows and Android devices. Include a large synthetic session with bulky tool results. Record cold and warm session-list latency, last 20 turns, context selection, artifact lookup, peak memory and bytes transferred for one new turn. Report measured results without assuming SQLite wins every case.

## 8. Acceptance checklist

Use test accounts A and B, a desktop, a phone and a fresh replacement installation. Put unique synthetic markers in titles, tool arguments, nested JSON, filenames and file bytes. Items marked `[Pkg]` are first proven deterministically in Phases P1–P4 before host sign-off in H1–H4.

- [ ] `[Pkg + Host]` No marker, unwrapped key or recovery secret appears in sync requests, database exports, VFS mounts, object paths, previews, logs or diagnostic events. Check cloud inference separately.
- [ ] `[Pkg + Host]` A password reset restores sign-in only (Host). A replacement device restores using trusted approval or the recovery kit. Wrong recovery material leaves the vault unchanged.
- [ ] `[Pkg + Host]` Device removal prevents future sync and access to newly rotated content. Interrupt and resume rotation without losing earlier history.
- [ ] `[Pkg + Host]` Cross-account requests cannot read or modify records or files. Switching local accounts during a pending sync cannot upload to the new account.
- [ ] `[Pkg + Host]` Drop the response after server commit. Retry produces one accepted change. Crash during pull leaves either the complete page and cursor or neither.
- [ ] `[Pkg + Host]` Two offline replies to the same parent survive. A delayed edit cannot resurrect a deleted conversation, including after cursor expiry.
- [ ] `[Pkg + Host]` A modified envelope, mismatched record binding or truncated file fails verification. No unauthenticated content reaches the UI, VFS destination or agent.
- [ ] `[Host]` A tool exchange round-trips with correct IDs. Import never replays a side effect. A withheld result has a safe continuation path.
- [ ] `[Host]` Evicting context on the phone leaves desktop history intact. Local-only content stays local through summaries, exports to sync and derived artifacts.
- [ ] `[Host]` Rebuild local indexes from restored records. Compare the next model request against the expected fixture for the same provider and budget.

**Return to the maintainer** — Submit the completed evidence table, chosen defaults, changed files, migration and rollback commands, test results by platform, measured performance and unresolved risks. Clearly mark unrun tests and decisions requiring product approval. Keep cloud sync disabled until recovery, isolation and failure handling have been demonstrated.

## Engineering references

- [SQLite JSON functions and JSONB](https://sqlite.org/json1.html) — storage representation and version constraints.
- [PostgreSQL row security](https://www.postgresql.org/docs/current/ddl-rowsecurity.html) — owner and privileged-role exceptions.
- [libsodium XChaCha20-Poly1305](https://doc.libsodium.org/secret-key_cryptography/aead/chacha20-poly1305/xchacha20-poly1305_construction) and [secretstream](https://doc.libsodium.org/secret-key_cryptography/secretstream) — authenticated records and encrypted streams.
- [Android Keystore](https://developer.android.com/privacy-and-security/keystore) and [Windows DPAPI](https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptprotectdata) — platform integration points to verify.
- [Apple’s recovery model](https://support.apple.com/en-us/102651) — product reference for explaining recovery responsibilities.
