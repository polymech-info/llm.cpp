#pragma once

#include "llm/session_document_store.hpp"
#include "pm/database/store.hpp"

#include <filesystem>
#include <memory>
#include <mutex>

namespace media::llm::chat_sessions {

/// Local-only SQLite session documents over `pm::database::RecordStore`.
/// Sync stays off (`queue_sync = false`). Artifact bytes stay on VFS.
class SqliteSessionStore final : public SessionDocumentStore {
public:
    explicit SqliteSessionStore(std::filesystem::path db_path);

    [[nodiscard]] const char* backend_name() const noexcept override;
    [[nodiscard]] const std::filesystem::path& db_path() const noexcept { return db_path_; }
    [[nodiscard]] bool ready() const noexcept { return store_ != nullptr; }
    [[nodiscard]] const std::string& open_error() const noexcept { return open_error_; }

    bool load(const SessionDocumentKey& key,
              nlohmann::json& out_document,
              bool& found,
              std::string& err) override;
    bool save(const SessionDocumentKey& key,
              const nlohmann::json& document,
              std::string& err) override;
    bool remove(const SessionDocumentKey& key, std::string& err) override;
    bool list_ids(SessionDocumentKind kind,
                  const std::string& session_id,
                  std::vector<std::string>& out,
                  std::string& err) override;
    /// Transcript list rows from SQLite summary_json. Does not hydrate payloads.
    bool list_transcript_meta(std::vector<nlohmann::json>& out, std::string& err);
    bool remove_session(const std::string& session_id, std::string& err) override;

    /// Write readable JSON copies of one session, or every session, under `dest_dir`.
    /// Replaces `dest_dir/<id>` when that folder already exists.
    bool dump_session(const std::string& session_id,
                      const std::filesystem::path& dest_dir,
                      std::string& err);
    bool dump_all(const std::filesystem::path& dest_dir, std::string& err);

private:
    bool ensure_open(std::string& err);
    bool load_locked(const SessionDocumentKey& key,
                     nlohmann::json& out_document,
                     bool& found,
                     std::string& err);
    bool save_locked(const SessionDocumentKey& key,
                     const nlohmann::json& document,
                     std::string& err);
    bool remove_locked(const SessionDocumentKey& key, std::string& err);

    std::filesystem::path db_path_;
    std::unique_ptr<pm::database::RecordStore> store_;
    std::string open_error_;
    std::mutex mutex_;
};

} // namespace media::llm::chat_sessions
