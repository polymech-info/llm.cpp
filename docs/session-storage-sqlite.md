# Tanit | Local chat storage and end-to-end encrypted sync

Engineering handover · 30 December 2026 · Package architecture and phased plan for `database.cpp`, `encryption.cpp`, `vfs.cpp`, desktop, Android and the account service

**Goal** — A user can start a conversation offline on the desktop, continue on a phone and recover it on a replacement device. The operator of the sync service cannot decrypt the stored content, even with access to PostgreSQL, object storage and backups.

**First milestone** — Round-trip one conversation with a tool call and an artifact reference between two approved devices. Demonstrate that retries produce one copy, local context eviction leaves history intact and an account password reset alone cannot unlock the conversation.

**Delivery posture** — Build and verify the portable primitives, schemas, wire formats, and failure modes at the **package level** (`packages/database.cpp`, `packages/encryption.cpp`, `packages/vfs.cpp`) with standalone CLIs and `npm test` suites **before** touching `packages/llm.cpp`, Tanit desktop, Android, or the account service.

## 1. Assignment for the implementing agent

Verify all remaining `OPEN` entries against the repositories before touching host code. Entries marked `VERIFIED` below were inspected on 30 December 2026; entries marked `OPEN` remain to be traced before host integration (Phase H1+). Preserve existing public contracts where practical. Use synthetic fixtures only.

| Area | Trace or verify | Evidence and decision |
|---|---|---|
| Session persistence | Follow one completed turn from Android UI through JNI and native code, then repeat on desktop. Find file formats, sidecars, ID allocation, streaming checkpoints and concurrent writers. | OPEN (noted: `CMakeLists.txt` references `PME1` encrypted `sessions.json` via libsodium secretbox + DPAPI; exact turn/sidecar writer flow still to trace before `llm.cpp` integration). |
| Agent and context | Locate turn assembly, tool call/result matching, memory reduction, summaries, artifact extraction, replay and provider-specific payloads. Identify fields needed for faithful continuation. | OPEN (deferred until package-level phases P1–P4 pass). |
| SQLite | Identify actual linked versions per target, JSON availability, database location, connection ownership, migration runner and threading model. | VERIFIED: No native C++ SQLite target exists in `CMakeLists.txt`, `src/`, or `packages/` (only Android Kotlin `RecordingSearch.kt` uses platform `SQLiteDatabase`). **Decision:** Own a pinned SQLite amalgamation (≥ 3.45, enabling UTF-8 JSON and JSONB benchmarking with identical behavior on Windows and Android NDK) inside the fresh `packages/database.cpp` package (`pm-database-lib`, `pm-database` CLI). |
| Identity and pairing | Trace the existing LAN pairing flow, pinned device identity, user verification, key storage and device removal. Check references to PME2, Ed25519 and libsodium against source. | PARTIALLY VERIFIED: `packages/encryption.cpp` implements Ed25519 `Identity`, pinned 3-message `Handshake` (`PMEH` → `PME2/v1` XChaCha20-Poly1305), `pm::room::Broker` (`PairOffer`/`PairAccept`/`Fingerprint`), `FileOffer` (`PMFO`, cleartext manifest — unsuitable as-is for private sync manifests), and `PMD1/v1` datagrams; Windows-only so far (`SA-16` Linux/Android NDK open). Local key wrapping exists in `packages/commons.cpp/src/storage/secure_storage_win.cpp` (DPAPI + Windows Hello TPM + `MockWindowsHello`); `secure_storage_linux.cpp` is currently a plaintext pass-through and must fail closed for real vaults; `commons.cpp/src/security/backends/win/WinDpapiCrypto.cpp` is a stub. `packages/win32/` owns UIA/clipboard/shell, not DPAPI. Host LAN pairing in `packages/server.cpp` and Android Keystore still OPEN. |
| Account service | Identify stable account subject, profile boundary, authorization middleware, account switching, PostgreSQL migrations, role privileges and deletion lifecycle. | OPEN (`packages/postgres` exists as a small static lib; live account service schema/RLS still to trace before Phase H3). |
| Transfer and storage | Inspect existing sync journal, VFS, cloud home, resumable uploads and URL generation. Verify whether paths, hashes or previews reach the server. | PARTIALLY VERIFIED: `packages/vfs.cpp` (`pm-vfs-lib`, `pm-vfs-client`, `pm-vfs`) provides jailed mounts/binds, `open_read`, `write_stream`, `CommitGuard`, `operation_id`, and `pm::vfs::ops`. No pre/post encryption hook exists on `Store` yet. **Decision:** Add an opt-in pre/post byte/stream transform hook in `packages/vfs.cpp` (off by default; wired to `encryption.cpp` `secretstream` for encrypted blob staging/reads). Cloud home & resumable HTTP URLs still OPEN. |
| AI and diagnostics | Trace direct provider, proxy, remote agent, telemetry, crash reporting, HTTP logging, device backup and export paths. | OPEN (deferred to host integration). |
| Build and tests | Record exact native, Android and server build/test commands, CI targets and fixture locations. | PARTIALLY VERIFIED: PolyMech standalone packages use per-package `CMakeLists.txt`, `CMakePresets.json`, `scripts/cmake.mjs`, `scripts/ninja.mjs`, `package.json`, CLI11 + nlohmann JSON stdout (exit 0/1/2), and root `package.json` aliases (`build:cpp:<pkg>`, `test:pm-<pkg>`). `encryption.cpp` and `vfs.cpp` follow this contract; `database.cpp` currently has `.gitignore` and `LICENSE` only and will be scaffolded to match. |

Return a small implementation plan mapped to these findings. Flag any design change that alters who can decrypt data. Do not silently downgrade encryption when an integration is missing.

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
| P3. Opt-in VFS encryption hooks | `packages/vfs.cpp` | Narrow pre-write / post-read byte-stream transform hook on `Store` / artifact staging (default build stays zero-crypto). Opt-in test adapter wiring `encryption.cpp` `secretstream` + random object naming + mandatory `FINAL` tag verification before `publish_local`. | `npm run test:pm-vfs` passes with hooks off (no regression) and with opt-in crypto on: ciphertext-only bytes on mount, truncated/tampered streams rejected before publish, abandoned staging files wiped. |
| P4. Cross-package round-trip | `database.cpp` + `encryption.cpp` + `vfs.cpp` | Package-level integration driver composing two real SQLite files (`pm-database-lib`), real vault envelopes & `secretstream` (`pm-encryption-lib`), encrypted VFS mounts (`pm-vfs-lib`), and the in-memory sync server. | Exercises the package-testable items of Section 8 end-to-end (two-device convergence, offline branches/tombstones, dropped acks, crash mid-pull, recovery kit restore, device revoke + interrupted epoch rotation, Account A/B isolation) without touching `llm.cpp`, Tanit, or Android. |

### Host and service integration (gated on P1–P4 green)

| Stage | Deliverable | Exit condition |
|---|---|---|
| H0. Map host internals | Complete remaining `OPEN` rows in Section 1 (`llm.cpp` turns/tools, `server.cpp` pairing, Android Keystore, account service Postgres/RLS, diagnostics) and threat model. | Actual host integration points and unknowns documented. |
| H1. Local chat store (`llm.cpp`) | Chat domain tables/migrations over `pm-database-lib`, tool-result allowlist/redactor, local-only privacy propagation, and resumable staging importer behind a flag. | Existing history opens offline and context construction matches fixtures on Windows and Android. |
| H2. Platform trust & NDK | Configure `database.cpp` + `encryption.cpp` (`SA-16`) on Android NDK + Linux; wire Windows DPAPI/Hello (`commons.cpp/src/storage/secure_storage_win.cpp`) and Android Keystore; fail closed on non-secure wrappers. | Windows and Android pass identical KAT vectors, read each other's encrypted test records, and reject unapproved clients. |
| H3. Account service & incremental sync | PostgreSQL tables, RLS, per-vault write serialization, resumable encrypted blob upload, outbox/cursor worker over live transport. | Offline desktop + phone edits converge under retries, concurrent branches, cursor expiry, and restarts. |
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
