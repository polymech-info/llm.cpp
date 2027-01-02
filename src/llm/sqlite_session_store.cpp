#include "llm/sqlite_session_store.hpp"

#include <fstream>
#include <system_error>

#include "pm/database/error.hpp"
#include "pm/database/types.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <sstream>
#include <iomanip>

namespace media::llm::chat_sessions {
namespace {

constexpr const char* k_account_id = "local";
constexpr const char* k_vault_id = "chat";

const char* collection_name(SessionDocumentKind kind)
{
    switch (kind) {
    case SessionDocumentKind::Transcript:
        return "session";
    case SessionDocumentKind::Memory:
        return "session-memory";
    case SessionDocumentKind::Log:
        return "session-log";
    }
    return "session";
}

std::string fnv_suffix(const std::string& value)
{
    std::uint32_t hash = 2166136261u;
    for (unsigned char c : value) {
        hash ^= c;
        hash *= 16777619u;
    }
    std::ostringstream out;
    out << '_' << std::hex << std::setw(8) << std::setfill('0') << hash;
    return out.str();
}

std::string bounded_record_id(std::string value)
{
    if (value.size() <= 128)
        return value;
    const std::string tail = fnv_suffix(value);
    value.resize(128 - tail.size());
    return value + tail;
}

const char* record_prefix(SessionDocumentKind kind)
{
    switch (kind) {
    case SessionDocumentKind::Transcript:
        return "t.";
    case SessionDocumentKind::Memory:
        return "m.";
    case SessionDocumentKind::Log:
        return "l.";
    }
    return "t.";
}

std::string record_id_for(const SessionDocumentKey& key)
{
    const std::string session_id = sanitize_document_id(key.session_id);
    if (key.kind != SessionDocumentKind::Log)
        return bounded_record_id(std::string(record_prefix(key.kind)) + session_id);
    const std::string log_id = sanitize_document_id(key.log_id);
    return bounded_record_id(std::string(record_prefix(key.kind)) + session_id + "__" + log_id);
}

std::string session_id_from_record(SessionDocumentKind kind, const std::string& record_id)
{
    const std::string prefix = record_prefix(kind);
    if (record_id.rfind(prefix, 0) != 0)
        return {};
    const std::string rest = record_id.substr(prefix.size());
    if (kind != SessionDocumentKind::Log)
        return rest;
    const auto split = rest.find("__");
    if (split == std::string::npos)
        return {};
    return rest.substr(0, split);
}

std::string summary_for(const SessionDocumentKey& key, const nlohmann::json& document)
{
    nlohmann::json summary{
        {"kind", collection_name(key.kind)},
        {"session_id", sanitize_document_id(key.session_id)},
    };
    if (key.kind == SessionDocumentKind::Log)
        summary["log_id"] = sanitize_document_id(key.log_id);
    if (document.is_object()) {
        if (document.contains("title") && document["title"].is_string())
            summary["title"] = document["title"];
        if (document.contains("createdAt"))
            summary["createdAt"] = document["createdAt"];
        if (document.contains("updatedAt"))
            summary["updatedAt"] = document["updatedAt"];
        if (document.contains("updated_at"))
            summary["updated_at"] = document["updated_at"];
        if (document.contains("entries") && document["entries"].is_array())
            summary["entryCount"] = document["entries"].size();
    }
    return summary.dump();
}

bool parse_payload(const std::vector<std::uint8_t>& payload, nlohmann::json& out, std::string& err)
{
    const auto* begin = reinterpret_cast<const char*>(payload.data());
    out = nlohmann::json::parse(begin, begin + payload.size(), nullptr, false);
    if (out.is_discarded() || (!out.is_object() && !out.is_array())) {
        err = "invalid sqlite session json";
        out = nullptr;
        return false;
    }
    return true;
}

std::string log_id_from_record(const std::string& session_id, const std::string& record_id)
{
    const std::string prefix = std::string("l.") + session_id + "__";
    if (record_id.rfind(prefix, 0) == 0)
        return record_id.substr(prefix.size());
    return {};
}

} // namespace

SqliteSessionStore::SqliteSessionStore(std::filesystem::path db_path)
    : db_path_(std::move(db_path))
{
}

const char* SqliteSessionStore::backend_name() const noexcept
{
    return "sqlite";
}

bool SqliteSessionStore::ensure_open(std::string& err)
{
    if (store_)
        return true;
    if (!open_error_.empty()) {
        err = open_error_;
        return false;
    }
    pm::database::OpenOptions opts;
    opts.backend = pm::database::BackendKind::Sqlite;
    opts.path = db_path_;
    opts.wal = true;
    pm::database::Error open_err;
    store_ = pm::database::open_store(opts, open_err);
    if (!store_ || open_err) {
        open_error_ = open_err ? open_err.message : "sqlite session store open failed";
        store_.reset();
        err = open_error_;
        return false;
    }
    return true;
}

bool SqliteSessionStore::load_locked(const SessionDocumentKey& key,
                                     nlohmann::json& out_document,
                                     bool& found,
                                     std::string& err)
{
    found = false;
    out_document = nullptr;
    const std::string record_id = record_id_for(key);
    if (record_id.empty() || (key.kind == SessionDocumentKind::Log && sanitize_document_id(key.log_id).empty()))
        return true;
    pm::database::Record record;
    const auto got = store_->get_record(k_account_id, k_vault_id, record_id, true, record);
    if (got) {
        if (got.code == pm::database::ErrorCode::NotFound ||
            got.code == pm::database::ErrorCode::Tombstoned)
            return true;
        err = got.message;
        return false;
    }
    if (record.meta.action == pm::database::RecordAction::Tombstone)
        return true;
    if (record.meta.collection != collection_name(key.kind))
        return true;
    if (!parse_payload(record.payload, out_document, err))
        return false;
    found = true;
    return true;
}

bool SqliteSessionStore::save_locked(const SessionDocumentKey& key,
                                     const nlohmann::json& document,
                                     std::string& err)
{
    const std::string record_id = record_id_for(key);
    if (record_id.empty()) {
        err = "missing session id";
        return false;
    }
    if (key.kind == SessionDocumentKind::Log && sanitize_document_id(key.log_id).empty()) {
        err = "missing log id";
        return false;
    }
    const std::string text = document.dump();
    pm::database::PutOptions opts;
    opts.account_id = k_account_id;
    opts.vault_id = k_vault_id;
    opts.collection = collection_name(key.kind);
    opts.record_id = record_id;
    opts.parent_id = sanitize_document_id(key.session_id);
    opts.summary_json = summary_for(key, document);
    opts.queue_sync = false;
    opts.payload_is_json = true;
    pm::database::RecordMeta meta;
    const auto put = store_->put_record(
        opts,
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()),
        meta);
    if (put) {
        err = put.message;
        return false;
    }
    return true;
}

bool SqliteSessionStore::remove_locked(const SessionDocumentKey& key, std::string& err)
{
    const std::string record_id = record_id_for(key);
    if (record_id.empty())
        return true;
    pm::database::DeleteOptions opts;
    opts.account_id = k_account_id;
    opts.vault_id = k_vault_id;
    opts.collection = collection_name(key.kind);
    opts.record_id = record_id;
    opts.queue_sync = false;
    pm::database::RecordMeta meta;
    const auto deleted = store_->delete_record(opts, meta);
    if (deleted && deleted.code != pm::database::ErrorCode::NotFound &&
        deleted.code != pm::database::ErrorCode::Tombstoned) {
        err = deleted.message;
        return false;
    }
    return true;
}

bool SqliteSessionStore::load(const SessionDocumentKey& key,
                              nlohmann::json& out_document,
                              bool& found,
                              std::string& err)
{
    err.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    return load_locked(key, out_document, found, err);
}

bool SqliteSessionStore::save(const SessionDocumentKey& key,
                              const nlohmann::json& document,
                              std::string& err)
{
    err.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    return save_locked(key, document, err);
}

bool SqliteSessionStore::remove(const SessionDocumentKey& key, std::string& err)
{
    err.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    return remove_locked(key, err);
}

bool SqliteSessionStore::list_ids(SessionDocumentKind kind,
                                  const std::string& session_id,
                                  std::vector<std::string>& out,
                                  std::string& err)
{
    err.clear();
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    const std::string sid = sanitize_document_id(session_id);
    std::size_t offset = 0;
    for (;;) {
        pm::database::QueryOptions query;
        query.account_id = k_account_id;
        query.vault_id = k_vault_id;
        query.collection = collection_name(kind);
        query.include_payload = false;
        query.limit = 200;
        query.offset = offset;
        if (kind == SessionDocumentKind::Log && !sid.empty())
            query.parent_id = sid;
        std::vector<pm::database::Record> rows;
        const auto listed = store_->query_records(query, rows);
        if (listed) {
            err = listed.message;
            return false;
        }
        if (rows.empty())
            break;
        for (const auto& row : rows) {
            if (kind == SessionDocumentKind::Log) {
                const std::string log_id = log_id_from_record(sid, row.meta.record_id);
                if (!log_id.empty())
                    out.push_back(log_id);
            } else {
                const std::string id = session_id_from_record(kind, row.meta.record_id);
                if (!id.empty())
                    out.push_back(id);
            }
        }
        if (rows.size() < query.limit)
            break;
        offset += rows.size();
    }
    return true;
}

bool SqliteSessionStore::list_transcript_meta(std::vector<nlohmann::json>& out, std::string& err)
{
    err.clear();
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    std::size_t offset = 0;
    for (;;) {
        pm::database::QueryOptions query;
        query.account_id = k_account_id;
        query.vault_id = k_vault_id;
        query.collection = collection_name(SessionDocumentKind::Transcript);
        query.include_payload = false;
        query.limit = 200;
        query.offset = offset;
        std::vector<pm::database::Record> rows;
        const auto listed = store_->query_records(query, rows);
        if (listed) {
            err = listed.message;
            return false;
        }
        if (rows.empty())
            break;
        for (const auto& row : rows) {
            const std::string id = session_id_from_record(SessionDocumentKind::Transcript, row.meta.record_id);
            if (id.empty())
                continue;
            nlohmann::json meta = nlohmann::json::object();
            if (!row.meta.summary_json.empty()) {
                meta = nlohmann::json::parse(row.meta.summary_json, nullptr, false);
                if (meta.is_discarded() || !meta.is_object())
                    meta = nlohmann::json::object();
            }
            meta["id"] = id;
            if (!meta.contains("title") || !meta["title"].is_string() || meta["title"].get<std::string>().empty())
                meta["title"] = "Chat";
            out.push_back(std::move(meta));
        }
        if (rows.size() < query.limit)
            break;
        offset += rows.size();
    }
    return true;
}

bool SqliteSessionStore::remove_session(const std::string& session_id, std::string& err)
{
    err.clear();
    const std::string sid = sanitize_document_id(session_id);
    if (sid.empty() || sid == "session")
        return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_open(err))
        return false;
    if (!remove_locked(transcript_key(sid), err))
        return false;
    if (!remove_locked(memory_key(sid), err))
        return false;
    std::vector<std::string> logs;
    std::size_t offset = 0;
    for (;;) {
        pm::database::QueryOptions query;
        query.account_id = k_account_id;
        query.vault_id = k_vault_id;
        query.collection = collection_name(SessionDocumentKind::Log);
        query.parent_id = sid;
        query.limit = 200;
        query.offset = offset;
        std::vector<pm::database::Record> rows;
        const auto listed = store_->query_records(query, rows);
        if (listed) {
            err = listed.message;
            return false;
        }
        if (rows.empty())
            break;
        for (const auto& row : rows) {
            const std::string log_id = log_id_from_record(sid, row.meta.record_id);
            if (!log_id.empty())
                logs.push_back(log_id);
        }
        if (rows.size() < query.limit)
            break;
        offset += rows.size();
    }
    for (const auto& log_id : logs) {
        if (!remove_locked(log_key(sid, log_id), err))
            return false;
    }
    return true;
}

namespace {

bool write_dump_json(const std::filesystem::path& path, const nlohmann::json& document, std::string& err)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec && !std::filesystem::is_directory(path.parent_path())) {
        err = ec.message();
        return false;
    }
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "dump open failed";
        return false;
    }
    out << document.dump(2);
    if (!out.good()) {
        err = "dump write failed";
        return false;
    }
    return true;
}

} // namespace

bool SqliteSessionStore::dump_session(const std::string& session_id,
                                      const std::filesystem::path& dest_dir,
                                      std::string& err)
{
    err.clear();
    const std::string sid = sanitize_document_id(session_id);
    if (sid.empty()) {
        err = "missing session id";
        return false;
    }
    const auto session_dir = dest_dir / sid;
    std::error_code ec;
    if (std::filesystem::exists(session_dir, ec)) {
        std::filesystem::remove_all(session_dir, ec);
        if (ec) {
            err = ec.message();
            return false;
        }
    }
    nlohmann::json document;
    bool found = false;
    if (!load(transcript_key(sid), document, found, err))
        return false;
    if (found && !write_dump_json(session_dir / "transcript.json", document, err))
        return false;
    if (!load(memory_key(sid), document, found, err))
        return false;
    if (found && !write_dump_json(session_dir / "memory.json", document, err))
        return false;
    std::vector<std::string> logs;
    if (!list_ids(SessionDocumentKind::Log, sid, logs, err))
        return false;
    for (const auto& log_id : logs) {
        if (!load(log_key(sid, log_id), document, found, err))
            return false;
        if (found && !write_dump_json(session_dir / "logs" / (sanitize_document_id(log_id) + ".json"), document, err))
            return false;
    }
    return true;
}

bool SqliteSessionStore::dump_all(const std::filesystem::path& dest_dir, std::string& err)
{
    err.clear();
    std::vector<std::string> ids;
    if (!list_ids(SessionDocumentKind::Transcript, {}, ids, err))
        return false;
    std::vector<std::string> memory_ids;
    if (!list_ids(SessionDocumentKind::Memory, {}, memory_ids, err))
        return false;
    for (const auto& id : memory_ids) {
        if (std::find(ids.begin(), ids.end(), id) == ids.end())
            ids.push_back(id);
    }
    for (const auto& id : ids) {
        if (!dump_session(id, dest_dir, err))
            return false;
    }
    return true;
}

} // namespace media::llm::chat_sessions
