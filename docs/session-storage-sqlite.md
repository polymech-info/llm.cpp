# Tanit | Local chat storage and end-to-end encrypted sync

Engineering handover · 29 December 2026 · Proposed design for Android, Windows and the account service

**Goal** — A user can start a conversation offline on the desktop, continue on a phone and recover it on a replacement device. The operator of the sync service cannot decrypt the stored content, even with access to PostgreSQL, object storage and backups.

**First milestone** — Round-trip one conversation with a tool call and an artifact reference between two approved devices. Demonstrate that retries produce one copy, local context eviction leaves history intact and an account password reset alone cannot unlock the conversation.

## 1. Assignment for the implementing agent

Inspect the current repositories before choosing interfaces. This document draws on design discussions. No source tree, server deployment or production keys were inspected. All schema names and routes below are proposals. Preserve existing public contracts where practical.

**Complete this table in the project handover.** Replace each open entry with repository-relative paths, symbols, a short finding and the resulting decision. Record the inspected commit for each repository. If a component is absent or inaccessible, identify the owner or missing dependency and keep the affected feature disabled. Use synthetic fixtures only.

| Area | Trace or verify | Evidence and decision |
|---|---|---|
| Session persistence | Follow one completed turn from Android UI through JNI and native code, then repeat on desktop. Find file formats, sidecars, ID allocation, streaming checkpoints and concurrent writers. | OPEN |
| Agent and context | Locate turn assembly, tool call/result matching, memory reduction, summaries, artifact extraction, replay and provider-specific payloads. Identify fields needed for faithful continuation. | OPEN |
| SQLite | Identify actual linked versions per target, JSON availability, database location, connection ownership, migration runner and threading model. | OPEN |
| Identity and pairing | Trace the existing LAN pairing flow, pinned device identity, user verification, key storage and device removal. Check references to PME2, Ed25519 and libsodium against source. | OPEN |
| Account service | Identify stable account subject, profile boundary, authorization middleware, account switching, PostgreSQL migrations, role privileges and deletion lifecycle. | OPEN |
| Transfer and storage | Inspect existing sync journal, VFS, cloud home, resumable uploads and URL generation. Verify whether paths, hashes or previews reach the server. | OPEN |
| AI and diagnostics | Trace direct provider, proxy, remote agent, telemetry, crash reporting, HTTP logging, device backup and export paths. | OPEN |
| Build and tests | Record exact native, Android and server build/test commands, CI targets and fixture locations. | OPEN |

Return a small implementation plan mapped to these findings. Flag any design change that alters who can decrypt data. Do not silently downgrade encryption when an integration is missing.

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

| Stage | Deliverable | Exit condition |
|---|---|---|
| 0. Map the system | Completed evidence table, decisions, representative sanitized fixtures and threat model | Actual integration points and unknowns documented |
| 1. Local store | SQLite adapter, versioned migrations and resumable importer behind a flag | Existing history opens offline and context construction matches fixtures |
| 2. Device trust | Local key protection, approval, recovery and encrypted fixture exchange | Two native clients read the same test record and an unapproved client cannot |
| 3. Incremental sync | Account service, outbox, cursor, revision checks and tombstones | Offline edits converge under retries, concurrent branches and restarts |
| 4. Artifacts and memory | Encrypted file transfer, local extraction and provenance | A second device can continue the conversation with correct availability markers |
| 5. Release | Revocation, rotation, retention, privacy review and user-facing recovery instructions | Acceptance evidence recorded and key-management design reviewed |

**Migration and rollback** — Import files and sidecars into a staging database. Preserve existing stable IDs or persist an old-to-new mapping. Validate counts, parent links, tool associations, attachments and reconstructed prompts. Quarantine malformed entries with redacted diagnostics. Repeat the import to prove idempotency. Keep originals untouched during validation. Document how to export post-cutover changes before rolling back. Avoid two independent active writers. Existing plaintext exports and backups need their own retention decision.

**Performance check** — Compare the current implementation with SQLite on the same Windows and Android devices. Include a large synthetic session with bulky tool results. Record cold and warm session-list latency, last 20 turns, context selection, artifact lookup, peak memory and bytes transferred for one new turn. Report measured results without assuming SQLite wins every case.

## 8. Acceptance checklist

Use test accounts A and B, a desktop, a phone and a fresh replacement installation. Put unique synthetic markers in titles, tool arguments, nested JSON, filenames and file bytes.

- [ ] No marker, unwrapped key or recovery secret appears in sync requests, database exports, object paths, previews, logs or diagnostic events. Check cloud inference separately.
- [ ] A password reset restores sign-in only. A replacement device restores using trusted approval or the recovery kit. Wrong recovery material leaves the vault unchanged.
- [ ] Device removal prevents future sync and access to newly rotated content. Interrupt and resume rotation without losing earlier history.
- [ ] Cross-account requests cannot read or modify records or files. Switching local accounts during a pending sync cannot upload to the new account.
- [ ] Drop the response after server commit. Retry produces one accepted change. Crash during pull leaves either the complete page and cursor or neither.
- [ ] Two offline replies to the same parent survive. A delayed edit cannot resurrect a deleted conversation, including after cursor expiry.
- [ ] A modified envelope, mismatched record binding or truncated file fails verification. No unauthenticated content reaches the UI or agent.
- [ ] A tool exchange round-trips with correct IDs. Import never replays a side effect. A withheld result has a safe continuation path.
- [ ] Evicting context on the phone leaves desktop history intact. Local-only content stays local through summaries, exports to sync and derived artifacts.
- [ ] Rebuild local indexes from restored records. Compare the next model request against the expected fixture for the same provider and budget.

**Return to the maintainer** — Submit the completed evidence table, chosen defaults, changed files, migration and rollback commands, test results by platform, measured performance and unresolved risks. Clearly mark unrun tests and decisions requiring product approval. Keep cloud sync disabled until recovery, isolation and failure handling have been demonstrated.

## Engineering references

- [SQLite JSON functions and JSONB](https://sqlite.org/json1.html) — storage representation and version constraints.
- [PostgreSQL row security](https://www.postgresql.org/docs/current/ddl-rowsecurity.html) — owner and privileged-role exceptions.
- [libsodium XChaCha20-Poly1305](https://doc.libsodium.org/secret-key_cryptography/aead/chacha20-poly1305/xchacha20-poly1305_construction) and [secretstream](https://doc.libsodium.org/secret-key_cryptography/secretstream) — authenticated records and encrypted streams.
- [Android Keystore](https://developer.android.com/privacy-and-security/keystore) and [Windows DPAPI](https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptprotectdata) — platform integration points to verify.
- [Apple’s recovery model](https://support.apple.com/en-us/102651) — product reference for explaining recovery responsibilities.
