#pragma once

#include "security/security_defaults.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace media::llm::chat_sessions {

enum class StoreBackend {
    Sqlite,
};

enum class ProtectionMode {
    Plain,
    Signed,
    Encrypted,
    EncryptedWithUserPresence,
};

struct DeleteResult {
    bool removed = false;
    bool agent_session_removed = false;
    int agent_logs_removed = 0;
    std::string agent_task_id;
};

struct StoreOptions {
    StoreBackend backend = StoreBackend::Sqlite;
    ProtectionMode protection = ProtectionMode::Plain;
    std::filesystem::path root_override;
    int max_sessions = pm::security::k_session_storage_max_sessions_default;
};

struct PruneOptions {
    int keep_latest = 0;
};

struct PruneResult {
    int sessions_removed = 0;
    int documents_removed = 0;
};

StoreOptions active_options();
bool using_secure_storage();
bool using_sqlite_storage();
const char* backend_token();

/// Reserved memory-document id for cross-session user facts (`m.global`).
inline constexpr const char* k_global_memory_id = "global";

[[nodiscard]] inline bool is_global_memory_id(const std::string& id)
{
    return id == k_global_memory_id;
}

/// Fill `out` with persisted session memory-document ids for the active backend.
/// The reserved global-memory id is omitted. An empty list is a successful listing.
/// Returns false only when listing fails.
bool try_list_secure_memory_ids(std::vector<std::string>& out, std::string& err);
bool list_session_memory_ids(std::vector<std::string>& out, std::string& err);
bool list_session_log_ids(const std::string& session_id,
                          std::vector<std::string>& out,
                          std::string& err);
std::filesystem::path store_dir();
std::filesystem::path session_path(const std::string& id);

nlohmann::json meta_row(const nlohmann::json& session);
std::vector<nlohmann::json> list_meta(std::string& err);
bool load(const std::string& id, nlohmann::json& out_session, std::string& err);
bool save(const nlohmann::json& session, std::string& err);
bool merge_host_fields(const std::string& id, const nlohmann::json& patch, std::string& err);
std::string lookup_agent_task_id(const std::string& chat_session_id);
bool store_agent_task_id(const std::string& chat_session_id, const std::string& agent_task_id, std::string& err);
bool store_agent_log_path(const std::string& chat_session_id, const std::string& agent_log_path, std::string& err);
DeleteResult remove(const std::string& id, std::string& err);
/// Delete on-disk agent run logs (`agent.json` / `agent-*.json`) owned by this
/// session id, then remove the logging folder when it is empty.
int remove_agent_run_logs(const std::string& session_id);

bool load_session_memory_document(const std::string& session_id,
                                  nlohmann::json& out_document,
                                  bool& found,
                                  std::string& err);
bool save_session_memory_document(const std::string& session_id,
                                  const nlohmann::json& document,
                                  std::string& err);
bool load_global_memory_document(nlohmann::json& out_document,
                                 bool& found,
                                 std::string& err);
bool save_global_memory_document(const nlohmann::json& document, std::string& err);
bool delete_session_memory_document(const std::string& session_id, std::string& err);
/// Memory, every log, and the session document for one id. Missing documents are fine.
bool delete_session_sidecars(const std::string& session_id, std::string& err);
bool load_session_log_document(const std::string& session_id,
                               const std::string& log_id,
                               nlohmann::json& out_document,
                               bool& found,
                               std::string& err);
bool save_session_log_document(const std::string& session_id,
                               const std::string& log_id,
                               const nlohmann::json& document,
                               std::string& err);
bool delete_session_log_document(const std::string& session_id,
                                 const std::string& log_id,
                                 std::string& err);

/// Default export directory: `get_config_dir()/sessions_raw`.
std::filesystem::path default_export_dir();

/// Write readable JSON copies. Empty `dest_dir` uses `default_export_dir()`.
/// Layout: `dest_dir/<id>/transcript.json`, `memory.json`, and `logs/<log>.json`.
/// An existing `dest_dir/<id>` folder is replaced so a re-export overwrites it.
/// Encryption stays optional; export writes the stored document bytes as JSON.
bool dump_session(const std::string& session_id,
                  const std::filesystem::path& dest_dir,
                  std::string& err);
bool dump_store(const std::filesystem::path& dest_dir, std::string& err);
bool export_session(const std::string& session_id,
                    const std::filesystem::path& dest_dir,
                    std::string& err);
bool export_store(const std::filesystem::path& dest_dir, std::string& err);

struct AgentFinalTextSlice {
    std::string text;
    std::size_t total_bytes = 0;
    std::size_t offset = 0;
    bool truncated = false;
};

struct AgentToolResultSlice {
    std::string tool_name;
    std::string text;
    std::size_t total_bytes = 0;
    std::size_t offset = 0;
    bool truncated = false;
};

/// Resolve a trusted turn-pair log locator through session storage,
/// falling back to its runner-written JSON path, then return a bounded slice
/// of result.final_text. Missing/deleted logs report found=false without error.
bool load_agent_final_text(const std::string& session_id,
                           const std::string& log_id,
                           const std::string& fallback_path,
                           std::size_t offset,
                           std::size_t max_bytes,
                           AgentFinalTextSlice& out,
                           bool& found,
                           std::string& err);

/// Resolve one canonical tool_result event by transcript tool-call id and
/// return a UTF-8-safe bounded slice of its serialized envelope.
bool load_agent_tool_result(const std::string& session_id,
                            const std::string& log_id,
                            const std::string& fallback_path,
                            const std::string& tool_call_id,
                            std::size_t offset,
                            std::size_t max_bytes,
                            AgentToolResultSlice& out,
                            bool& found,
                            std::string& err);

/// Seed a visible chat transcript from a headless/assistant realtime agent
/// session, and copy the backend agent memory JSON into the default session
/// store for continuity after a UI handoff.
bool seed_from_agent_session(const std::string& session_id,
                             const std::string& source_session_dir,
                             std::string& err);

/// Low-level enumeration surface for future sidecars/embedding harvesters.
/// Returns session metadata plus first-class memory/artifact/security sidecar
/// entries without requiring callers to know which storage backend is active.
nlohmann::json query_store(std::string& err);

struct ChatSearchHit {
    std::string session_id;
    std::string title;
    std::string snippet;
    std::string source;
    long long updated_at = 0;
    int mark_start = 0;
    int mark_length = 0;
};

/// Case-insensitive substring search over transcripts, session memory, and
/// logs. Tool-created names and paths in those documents are included.
/// One hit per chat. Empty query returns no hits.
std::vector<ChatSearchHit> search_sessions(const std::string& query,
                                           int limit,
                                           std::string& err);
nlohmann::json encode_search_hits(const std::vector<ChatSearchHit>& hits);

struct ArtifactSearchHit {
    std::string path;
    std::string label;
    std::string snippet;
    std::string source;
    std::string session_id;
    std::string session_title;
    long long updated_at = 0;
    int mark_start = 0;
    int mark_length = 0;
};

/// Filename search over created artifacts: the persisted xblox / CLI MRU and
/// chat session file, image, and resultPaths. Empty query returns no hits.
std::vector<ArtifactSearchHit> search_artifacts(const std::string& query,
                                                int limit,
                                                std::string& err);
nlohmann::json encode_artifact_hits(const std::vector<ArtifactSearchHit>& hits);
PruneResult prune(const PruneOptions& options, std::string& err);

/// Collect filesystem artifact paths from recent chat sessions (file/image entries
/// and resultPaths), matching the viewer home-widget past-sessions behavior.
std::vector<std::string> recent_session_artifact_paths(int max_sessions,
                                                       int max_paths,
                                                       std::string& err);

} // namespace media::llm::chat_sessions
