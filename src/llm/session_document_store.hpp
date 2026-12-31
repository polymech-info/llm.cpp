#pragma once

#include <nlohmann/json.hpp>

#include <cctype>
#include <string>
#include <vector>

namespace media::llm::chat_sessions {

/// One persisted chat document. Transcript, memory, and log share a session id
/// and stay independently loadable so a list query does not hydrate run logs.
enum class SessionDocumentKind {
    Transcript,
    Memory,
    Log,
};

struct SessionDocumentKey {
    SessionDocumentKind kind = SessionDocumentKind::Transcript;
    std::string session_id;
    std::string log_id;
};

/// Backend-agnostic session document store.
///
/// Implementations own paths, URIs, and SQLite record ids. Callers pass
/// sanitized session and log ids and receive JSON documents. Missing documents
/// set `found` to false and return true. A corrupt or unreadable document
/// returns false so a later persist cannot replace it with an empty session.
class SessionDocumentStore {
public:
    virtual ~SessionDocumentStore() = default;

    [[nodiscard]] virtual const char* backend_name() const noexcept = 0;

    virtual bool load(const SessionDocumentKey& key,
                      nlohmann::json& out_document,
                      bool& found,
                      std::string& err) = 0;
    virtual bool save(const SessionDocumentKey& key,
                      const nlohmann::json& document,
                      std::string& err) = 0;
    virtual bool remove(const SessionDocumentKey& key, std::string& err) = 0;

    /// Transcript and memory listings ignore `session_id`. Log listing requires it.
    virtual bool list_ids(SessionDocumentKind kind,
                          const std::string& session_id,
                          std::vector<std::string>& out,
                          std::string& err) = 0;

    /// Transcript, memory, every log, and leftover sidecar files for one id.
    /// Missing documents are fine.
    virtual bool remove_session(const std::string& session_id, std::string& err) = 0;
};

[[nodiscard]] inline SessionDocumentKey transcript_key(std::string session_id)
{
    return SessionDocumentKey{SessionDocumentKind::Transcript, std::move(session_id), {}};
}

[[nodiscard]] inline SessionDocumentKey memory_key(std::string session_id)
{
    return SessionDocumentKey{SessionDocumentKind::Memory, std::move(session_id), {}};
}

[[nodiscard]] inline SessionDocumentKey log_key(std::string session_id, std::string log_id)
{
    return SessionDocumentKey{SessionDocumentKind::Log, std::move(session_id), std::move(log_id)};
}

[[nodiscard]] inline std::string sanitize_document_id(const std::string& id)
{
    std::string out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.')
            out.push_back(static_cast<char>(c));
        else
            out.push_back('_');
    }
    while (!out.empty() && out.front() == '.')
        out.erase(out.begin());
    return out;
}

} // namespace media::llm::chat_sessions
