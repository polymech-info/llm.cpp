#include "llm/chat_session_store.hpp"
#include "llm/session_document_store.hpp"
#include "llm/sqlite_session_store.hpp"
#include "json/json_utils.hpp"

#include "constants.hpp"
#include "core/settings_store.hpp"
#include "llm/agent_internal.hpp"
#include "llm/agent_memory.hpp"
#include "pm_branding_config.hpp"
#include "policy/app_policy.hpp"
#include "security/security_defaults.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include "fs/path_sanitizer.hpp"
#include "string/string_utils.hpp"

namespace media::llm::chat_sessions {
namespace {

constexpr int k_max_sessions = 50;
constexpr const char* k_env_backend = "PM_CHAT_SESSION_STORE";
constexpr const char* k_env_root = "PM_CHAT_SESSION_STORE_ROOT";
constexpr const char* k_env_protection = "PM_CHAT_SESSION_STORE_PROTECTION";
constexpr const char* k_env_max_sessions = "PM_CHAT_SESSION_STORE_MAX";

long long now_unix_ms()
{
    namespace chr = std::chrono;
    return chr::duration_cast<chr::milliseconds>(
        chr::system_clock::now().time_since_epoch()).count();
}

long long json_i64(const nlohmann::json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key)) return 0;
    const auto& v = j[key];
    if (v.is_number_integer()) return v.get<long long>();
    if (v.is_number_unsigned()) return static_cast<long long>(v.get<unsigned long long>());
    if (v.is_number_float()) return static_cast<long long>(v.get<double>());
    if (v.is_string()) {
        try { return std::stoll(v.get<std::string>()); } catch (...) {}
    }
    return 0;
}

bool atomic_write_json(const std::filesystem::path& path, const nlohmann::json& j, std::string& err)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec && !std::filesystem::is_directory(path.parent_path())) {
        err = ec.message();
        return false;
    }
    const std::filesystem::path tmp = media::llm::agent::detail::unique_sibling_temp(path);
    {
        std::ofstream f(tmp, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!f) {
            err = "open tmp failed";
            return false;
        }
        f << media::llm::agent::detail::safe_json_dump(j, 2);
        f.flush();
        if (!f.good()) {
            err = "write tmp failed";
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!media::llm::agent::detail::replace_file_preserving_destination(tmp, path)) {
        err = "replace failed";
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

bool read_json_file(const std::filesystem::path& path, nlohmann::json& out)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f) return false;
    out = media::json::try_parse(f);
    return !out.is_discarded();
}

void append_unique_string(nlohmann::json& arr, const std::string& value)
{
    if (!arr.is_array()) arr = nlohmann::json::array();
    for (const auto& el : arr) {
        if (el.is_string() && el.get<std::string>() == value)
            return;
    }
    arr.push_back(value);
}

std::vector<std::filesystem::path> collect_agent_log_paths(const nlohmann::json& session)
{
    std::vector<std::filesystem::path> out;
    if (!session.is_object()) return out;
    const std::string single = session.value("agent_log_path", std::string{});
    if (!single.empty()) out.emplace_back(single);
    const auto it = session.find("agent_log_paths");
    if (it != session.end() && it->is_array()) {
        for (const auto& el : *it) {
            if (el.is_string()) out.emplace_back(el.get<std::string>());
        }
    }
    return out;
}

using media::strutil::lower_ascii;

SessionDocumentStore& active_document_store();

bool env_is(const char* name, const char* expected)
{
    const char* value = std::getenv(name);
    return value && lower_ascii(value) == expected;
}

int env_int(const char* name, int fallback)
{
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    try {
        const int parsed = std::stoi(value);
        return parsed > 0 ? parsed : fallback;
    } catch (...) {
        return fallback;
    }
}

std::string safe_uri_segment(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '-' || c == '_' || c == '.')
            out.push_back(c);
        else
            out.push_back('_');
    }
    return out.empty() ? "session" : out;
}

void apply_backend_token(StoreOptions& options, const std::string& token)
{
    (void)token;
    options.backend = StoreBackend::Sqlite;
}

void apply_settings_backend_token(StoreOptions& options, const std::string& token)
{
    (void)token;
    options.backend = StoreBackend::Sqlite;
}

bool encryption_required(const StoreOptions& options)
{
    return options.protection == ProtectionMode::Encrypted
        || options.protection == ProtectionMode::EncryptedWithUserPresence;
}

bool reject_unconfigured_encryption(const StoreOptions& options, std::string& err)
{
    if (!encryption_required(options))
        return false;
    err = "session encryption is required but the SQLite codec is not configured";
    return true;
}

void apply_protection_token(StoreOptions& options, const std::string& token)
{
    const std::string value = lower_ascii(token);
    if (value == "plain") {
        options.protection = ProtectionMode::Plain;
    } else if (value == "signed" || value == "signed-only") {
        options.protection = ProtectionMode::Signed;
    } else if (value == "encrypted-up" || value == "encrypted+up") {
        options.protection = ProtectionMode::EncryptedWithUserPresence;
    } else if (value == "encrypted") {
        options.protection = ProtectionMode::Encrypted;
    }
}

void apply_settings_protection_token(StoreOptions& options, const std::string& token)
{
    const std::string value = lower_ascii(token);
#if defined(FEATURE_COMMAND_TEST) && FEATURE_COMMAND_TEST
    apply_protection_token(options, value);
#else
    if (value != "plain")
        apply_protection_token(options, value);
#endif
}

void apply_settings_options(StoreOptions& options)
{
    nlohmann::json security;
    std::string err;
    if (!media::settings::load_subtree(media::settings::SettingsSubtreeKeys::security, security, err) ||
        !security.is_object())
        return;
    const auto ss = security.find("secureStorage");
    if (ss == security.end() || !ss->is_object())
        return;
    const auto sessions = ss->find("sessions");
    if (sessions == ss->end() || !sessions->is_object())
        return;
    if (auto it = sessions->find("backend"); it != sessions->end() && it->is_string())
        apply_settings_backend_token(options, it->get<std::string>());
    if (auto it = sessions->find("root"); it != sessions->end() && it->is_string() && !it->get<std::string>().empty())
        options.root_override = media::path::path_from_utf8(it->get<std::string>());
    if (auto it = sessions->find("protection"); it != sessions->end() && it->is_string())
        apply_settings_protection_token(options, it->get<std::string>());
    if (auto it = sessions->find("maxSessions"); it != sessions->end() && it->is_number_integer()) {
        const int n = it->get<int>();
        if (n > 0) options.max_sessions = n;
    }
}

void apply_managed_policy_options(StoreOptions& options)
{
#if defined(FEATURE_WINDOWS_GPO) && FEATURE_WINDOWS_GPO
    // Managed policy keeps the SQLite store. Encryption stays optional unless
    // policy requires it; a missing codec then fails closed on save.
    options.backend = StoreBackend::Sqlite;

    const std::string root = pm::policy::policy_session_storage_root();
    if (!root.empty())
        options.root_override = media::path::path_from_utf8(root);

    const std::string protection = lower_ascii(pm::policy::policy_session_storage_protection());
    if (protection == "signed") {
        options.protection = ProtectionMode::Signed;
    } else if (protection == "encrypted") {
        if (options.protection == ProtectionMode::Plain || options.protection == ProtectionMode::Signed)
            options.protection = ProtectionMode::Encrypted;
    } else if (protection == "encrypted+up" || protection == "encrypted-up") {
        options.protection = ProtectionMode::EncryptedWithUserPresence;
    }

    if (pm::policy::policy_session_storage_require_encryption()) {
        if (options.protection == ProtectionMode::Plain || options.protection == ProtectionMode::Signed)
            options.protection = ProtectionMode::Encrypted;
    }
    if (pm::policy::policy_session_storage_require_signing() && options.protection == ProtectionMode::Plain)
        options.protection = ProtectionMode::Signed;
#endif
}

bool path_is_under_agent_sessions(const std::filesystem::path& path)
{
    try {
        std::error_code ec;
        const std::filesystem::path base =
            std::filesystem::absolute(agent::session_store_dir(), ec).lexically_normal();
        if (ec) return false;
        const std::filesystem::path p = std::filesystem::absolute(path, ec).lexically_normal();
        if (ec) return false;
        const std::string base_s = lower_ascii(media::path::path_to_utf8(base));
        const std::string p_s = lower_ascii(media::path::path_to_utf8(p));
        return p_s == base_s
            || (p_s.size() > base_s.size()
                && p_s.compare(0, base_s.size(), base_s) == 0
                && (p_s[base_s.size()] == '\\' || p_s[base_s.size()] == '/'));
    } catch (...) {
        return false;
    }
}

bool remove_agent_log_file(const std::filesystem::path& path, bool prune_empty_parent = true)
{
    if (path.empty() || path.extension() != ".json" || !path_is_under_agent_sessions(path))
        return false;
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec);
    if (removed && prune_empty_parent) {
        ec.clear();
        const std::filesystem::path parent = path.parent_path();
        std::error_code path_ec;
        const std::filesystem::path base =
            std::filesystem::absolute(agent::session_store_dir(), path_ec).lexically_normal();
        const std::filesystem::path parent_abs =
            std::filesystem::absolute(parent, path_ec).lexically_normal();
        if (!parent.empty() && parent_abs != base && path_is_under_agent_sessions(parent))
            std::filesystem::remove(parent, ec); // Only succeeds when the directory is empty.
    }
    return removed;
}

std::string json_object_string(const nlohmann::json& j, const char* object_key, const char* field)
{
    if (!j.is_object() || !j.contains(object_key) || !j[object_key].is_object())
        return {};
    return j[object_key].value(field, std::string{});
}

bool agent_log_belongs_to_session(const nlohmann::json& j, const std::string& session_id)
{
    if (session_id.empty() || !j.is_object())
        return false;
    return json_object_string(j, "agent", "session_id") == session_id
        || json_object_string(j, "agent", "chat_session_id") == session_id
        || json_object_string(j, "cli", "session_id") == session_id;
}

bool is_agent_run_log_filename(const std::string& name)
{
    return name == "agent.json" || name.rfind("agent-", 0) == 0;
}

int remove_agent_logs_for_task_id(const std::string& agent_task_id)
{
    if (agent_task_id.empty()) return 0;
    int removed = 0;
    std::error_code ec;
    const auto base = agent::session_store_dir();
    if (!std::filesystem::is_directory(base, ec) || ec) return 0;
    std::vector<std::filesystem::path> victims;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_directory(ec)) {
            const std::string dir_name = media::path::path_to_utf8(it->path().filename());
            if (dir_name == "resources" || dir_name == "chat-web")
                it.disable_recursion_pending();
            continue;
        }
        const std::filesystem::path path = it->path();
        if (!it->is_regular_file(ec) || path.extension() != ".json")
            continue;
        const std::string name = media::path::path_to_utf8(path.filename());
        if (!is_agent_run_log_filename(name))
            continue;
        try {
            std::ifstream f(path, std::ios::in | std::ios::binary);
            if (!f) continue;
            nlohmann::json j = media::json::try_parse(f);
            if (j.is_discarded()) continue;
            if (agent_log_belongs_to_session(j, agent_task_id))
                victims.push_back(path);
        } catch (...) {
        }
    }
    for (const auto& path : victims) {
        if (remove_agent_log_file(path, true))
            ++removed;
    }
    return removed;
}

void collect_session_ids_from_agent_log(const nlohmann::json& j,
                                       const std::string& chat_session_id,
                                       std::set<std::string>& out)
{
    if (!agent_log_belongs_to_session(j, chat_session_id))
        return;
    const std::string agent_sid = json_object_string(j, "agent", "session_id");
    const std::string cli_sid = json_object_string(j, "cli", "session_id");
    if (!agent_sid.empty())
        out.insert(agent_sid);
    if (!cli_sid.empty())
        out.insert(cli_sid);
}

void collect_related_session_ids_from_disk(const std::string& chat_session_id,
                                           std::set<std::string>& out)
{
    if (chat_session_id.empty())
        return;
    std::error_code ec;
    const auto base = agent::session_store_dir();
    if (!std::filesystem::is_directory(base, ec) || ec)
        return;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_directory(ec)) {
            const std::string dir_name = media::path::path_to_utf8(it->path().filename());
            if (dir_name == "resources" || dir_name == "chat-web")
                it.disable_recursion_pending();
            continue;
        }
        const std::filesystem::path path = it->path();
        if (!it->is_regular_file(ec) || path.extension() != ".json")
            continue;
        const std::string name = media::path::path_to_utf8(path.filename());
        if (!is_agent_run_log_filename(name))
            continue;
        try {
            std::ifstream f(path, std::ios::in | std::ios::binary);
            if (!f) continue;
            nlohmann::json j = media::json::try_parse(f);
            if (!j.is_discarded())
                collect_session_ids_from_agent_log(j, chat_session_id, out);
        } catch (...) {
        }
    }
}

void collect_related_session_ids_from_store_logs(const std::string& chat_session_id,
                                                 std::set<std::string>& out)
{
    if (chat_session_id.empty())
        return;
    std::vector<std::string> owners;
    std::string err;
    if (!active_document_store().list_ids(SessionDocumentKind::Transcript, {}, owners, err))
        return;
    std::vector<std::string> memory_ids;
    if (active_document_store().list_ids(SessionDocumentKind::Memory, {}, memory_ids, err)) {
        for (const auto& id : memory_ids) {
            if (std::find(owners.begin(), owners.end(), id) == owners.end())
                owners.push_back(id);
        }
    }
    for (const auto& owner_id : owners) {
        std::vector<std::string> logs;
        if (!active_document_store().list_ids(SessionDocumentKind::Log, owner_id, logs, err))
            continue;
        for (const auto& log_id : logs) {
            nlohmann::json document;
            bool found = false;
            if (!load_session_log_document(owner_id, log_id, document, found, err) || !found)
                continue;
            if (owner_id == chat_session_id || agent_log_belongs_to_session(document, chat_session_id)) {
                out.insert(owner_id);
                collect_session_ids_from_agent_log(document, chat_session_id, out);
                const std::string agent_sid = json_object_string(document, "agent", "session_id");
                if (!agent_sid.empty())
                    out.insert(agent_sid);
            }
        }
    }
}

std::set<std::string> collect_related_session_ids(const std::string& chat_session_id,
                                                 const std::string& agent_task_id)
{
    std::set<std::string> out;
    if (!chat_session_id.empty())
        out.insert(chat_session_id);
    if (!agent_task_id.empty())
        out.insert(agent_task_id);
    collect_related_session_ids_from_disk(chat_session_id, out);
    collect_related_session_ids_from_store_logs(chat_session_id, out);
    return out;
}

void remove_session_prefix_files(const std::string& session_id)
{
    const std::string fid = agent::sanitize_session_id(session_id);
    if (fid.empty())
        return;
    const auto dir = agent::session_store_dir();
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
        return;
    const std::string prefix = fid + ".";
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec))
            continue;
        const std::string name = media::path::path_to_utf8(entry.path().filename());
        if (name.rfind(prefix, 0) != 0)
            continue;
        std::filesystem::remove(entry.path(), ec);
    }
}

nlohmann::json entries_from_agent_session_file(const std::string& session_id,
                                               const std::string& source_session_dir,
                                               long long now_ms)
{
    nlohmann::json entries = nlohmann::json::array();
    if (session_id.empty() || source_session_dir.empty())
        return entries;
    try {
        const std::filesystem::path path =
            media::path::path_from_utf8(source_session_dir) / (session_id + ".json");
        nlohmann::json root;
        if (!read_json_file(path, root) || !root.is_object() ||
            !root.contains("events") || !root["events"].is_array())
            return entries;
        int id = 1;
        for (const auto& ev : root["events"]) {
            if (!ev.is_object()) continue;
            const std::string user = ev.value("user", std::string{});
            const std::string assistant = ev.value("assistant", std::string{});
            if (!user.empty()) {
                entries.push_back({{"id", id++}, {"role", "user"}, {"text", user}, {"ts", now_ms + id}});
            }
            if (!assistant.empty()) {
                entries.push_back({{"id", id++}, {"role", "assistant"}, {"text", assistant}, {"ts", now_ms + id}});
            }
        }
    } catch (...) {
        entries = nlohmann::json::array();
    }
    return entries;
}

void copy_agent_session_into_default_store(const std::string& session_id,
                                           const std::string& source_session_dir)
{
    if (session_id.empty() || source_session_dir.empty())
        return;
    try {
        const std::filesystem::path src =
            media::path::path_from_utf8(source_session_dir) / (session_id + ".json");
        nlohmann::json document;
        if (!read_json_file(src, document) || !document.is_object())
            return;
        nlohmann::json existing;
        bool found = false;
        std::string err;
        if (load_session_memory_document(session_id, existing, found, err) && found)
            return;
        (void)save_session_memory_document(session_id, document, err);
    } catch (...) {
    }
}

class UnavailableSessionStore final : public SessionDocumentStore {
public:
    explicit UnavailableSessionStore(std::string reason) : reason_(std::move(reason)) {}
    const char* backend_name() const noexcept override { return "unavailable"; }
    bool load(const SessionDocumentKey&, nlohmann::json& out, bool& found, std::string& err) override
    {
        out = nullptr;
        found = false;
        err = reason_;
        return false;
    }
    bool save(const SessionDocumentKey&, const nlohmann::json&, std::string& err) override
    {
        err = reason_;
        return false;
    }
    bool remove(const SessionDocumentKey&, std::string& err) override
    {
        err = reason_;
        return false;
    }
    bool list_ids(SessionDocumentKind, const std::string&, std::vector<std::string>& out, std::string& err) override
    {
        out.clear();
        err = reason_;
        return false;
    }
    bool remove_session(const std::string&, std::string& err) override
    {
        err = reason_;
        return false;
    }

private:
    std::string reason_;
};

std::filesystem::path sqlite_db_path(const StoreOptions& options)
{
    const auto root = options.root_override.empty() ? agent::session_store_dir() : options.root_override;
    return root / "chat-sessions.sqlite";
}

std::string store_cache_key(const StoreOptions& options)
{
    return std::to_string(static_cast<int>(options.backend)) + "|"
        + std::to_string(static_cast<int>(options.protection)) + "|"
        + media::path::path_to_utf8(options.root_override) + "|"
        + media::path::path_to_utf8(agent::session_store_dir());
}

std::unique_ptr<SessionDocumentStore> make_document_store(const StoreOptions& options)
{
#if defined(PM_LLM_WITH_DATABASE) && PM_LLM_WITH_DATABASE
    return std::make_unique<SqliteSessionStore>(sqlite_db_path(options));
#else
    (void)options;
    return std::make_unique<UnavailableSessionStore>("sqlite session storage is not compiled in");
#endif
}

struct DocumentStoreCache {
    std::recursive_mutex mutex;
    std::string key;
    std::unique_ptr<SessionDocumentStore> store;
};

DocumentStoreCache& document_store_cache()
{
    static DocumentStoreCache cache;
    return cache;
}

SessionDocumentStore& active_document_store()
{
    auto& cache = document_store_cache();
    const StoreOptions options = active_options();
    const std::string key = store_cache_key(options);
    if (!cache.store || cache.key != key) {
        cache.store = make_document_store(options);
        cache.key = key;
    }
    return *cache.store;
}

std::recursive_mutex& session_store_mutex()
{
    return document_store_cache().mutex;
}

} // namespace

StoreOptions active_options()
{
    StoreOptions options;
    options.max_sessions = pm::security::k_session_storage_max_sessions_default;
    apply_settings_options(options);
    const char* backend = std::getenv(k_env_backend);
    if (backend && *backend)
        apply_backend_token(options, backend);
    const char* root = std::getenv(k_env_root);
    if (root && *root)
        options.root_override = media::path::path_from_utf8(root);
    const char* protection = std::getenv(k_env_protection);
    if (protection && *protection) {
#if defined(FEATURE_COMMAND_TEST) && FEATURE_COMMAND_TEST
        apply_protection_token(options, protection);
#else
        const std::string value = lower_ascii(protection);
        if (value != "plain")
            apply_protection_token(options, value);
#endif
    }
    options.max_sessions = env_int(k_env_max_sessions, options.max_sessions);
    apply_managed_policy_options(options);
    return options;
}

bool using_secure_storage()
{
    return false;
}

bool using_sqlite_storage()
{
    return true;
}

const char* backend_token()
{
    return "sqlite";
}

bool list_session_memory_ids(std::vector<std::string>& out, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    out.clear();
    err.clear();
    if (!active_document_store().list_ids(SessionDocumentKind::Memory, {}, out, err))
        return false;
    std::erase_if(out, is_global_memory_id);
    return true;
}

bool try_list_secure_memory_ids(std::vector<std::string>& out, std::string& err)
{
    return list_session_memory_ids(out, err);
}

bool list_session_log_ids(const std::string& session_id,
                          std::vector<std::string>& out,
                          std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    out.clear();
    err.clear();
    if (session_id.empty()) {
        err = "missing session id";
        return false;
    }
    return active_document_store().list_ids(SessionDocumentKind::Log, session_id, out, err);
}

std::filesystem::path store_dir()
{
    return sqlite_db_path(active_options()).parent_path();
}

std::filesystem::path session_path(const std::string& id)
{
    (void)id;
    return sqlite_db_path(active_options());
}

nlohmann::json meta_row(const nlohmann::json& session)
{
    return nlohmann::json{{"id", session.value("id", std::string{})},
                          {"title", session.value("title", std::string{"Chat"})},
                          {"createdAt", json_i64(session, "createdAt")},
                          {"updatedAt", json_i64(session, "updatedAt")},
                          {"entryCount", session.contains("entries") && session["entries"].is_array()
                              ? session["entries"].size() : 0u}};
}

std::vector<nlohmann::json> list_meta(std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    std::vector<nlohmann::json> out;
    const StoreOptions options = active_options();
    auto* sqlite = dynamic_cast<SqliteSessionStore*>(&active_document_store());
    if (sqlite) {
        std::vector<nlohmann::json> rows;
        if (!sqlite->list_transcript_meta(rows, err))
            return out;
        for (auto& row : rows) {
            const std::string id = row.value("id", std::string{});
            if (id.empty())
                continue;
            const bool missing_title = !row.contains("title") || !row["title"].is_string()
                || row["title"].get<std::string>().empty() || row["title"] == "Chat";
            const bool missing_stamp = json_i64(row, "updatedAt") == 0 && json_i64(row, "createdAt") == 0;
            if (missing_title || missing_stamp) {
                nlohmann::json session;
                bool found = false;
                std::string load_err;
                if (active_document_store().load(transcript_key(id), session, found, load_err) && found && session.is_object()) {
                    out.push_back(meta_row(session));
                    continue;
                }
            }
            out.push_back(nlohmann::json{
                {"id", id},
                {"title", row.value("title", std::string{"Chat"})},
                {"createdAt", json_i64(row, "createdAt")},
                {"updatedAt", json_i64(row, "updatedAt")},
                {"entryCount", row.contains("entryCount") && row["entryCount"].is_number_unsigned()
                    ? row["entryCount"].get<std::uint64_t>()
                    : static_cast<std::uint64_t>(json_i64(row, "entryCount"))},
            });
        }
    } else {
        std::vector<std::string> ids;
        if (!active_document_store().list_ids(SessionDocumentKind::Transcript, {}, ids, err))
            return out;
        for (const auto& id : ids) {
            nlohmann::json session;
            bool found = false;
            std::string load_err;
            if (active_document_store().load(transcript_key(id), session, found, load_err) && found && session.is_object())
                out.push_back(meta_row(session));
        }
    }
    std::sort(out.begin(), out.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        return json_i64(a, "updatedAt") > json_i64(b, "updatedAt");
    });
    if (static_cast<int>(out.size()) > options.max_sessions)
        out.resize(options.max_sessions);
    return out;
}

bool load(const std::string& id, nlohmann::json& out_session, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    out_session = nullptr;
    if (id.empty()) {
        err = "missing id";
        return false;
    }
    bool found = false;
    if (!active_document_store().load(transcript_key(id), out_session, found, err))
        return false;
    if (!found)
        out_session = nullptr;
    return true;
}

bool save(const nlohmann::json& session, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    if (!session.is_object()) {
        err = "missing session";
        return false;
    }
    const std::string id = session.value("id", std::string{});
    if (id.empty()) {
        err = "missing session.id";
        return false;
    }
    if (reject_unconfigured_encryption(active_options(), err))
        return false;
    nlohmann::json merged = session;
    nlohmann::json existing;
    bool found = false;
    std::string load_err;
    if (active_document_store().load(transcript_key(id), existing, found, load_err) && found && existing.is_object()) {
        if (!merged.contains("agent_task_id") && existing.contains("agent_task_id"))
            merged["agent_task_id"] = existing["agent_task_id"];
        if (!merged.contains("agent_log_paths") && existing.contains("agent_log_paths"))
            merged["agent_log_paths"] = existing["agent_log_paths"];
    }
    return active_document_store().save(transcript_key(id), merged, err);
}

bool merge_host_fields(const std::string& id, const nlohmann::json& patch, std::string& err)
{
    err.clear();
    if (id.empty()) {
        err = "missing id";
        return false;
    }
    nlohmann::json session;
    if (!load(id, session, err)) return false;
    const long long now = now_unix_ms();
    if (!session.is_object()) {
        session = {{"id", id}, {"title", "Chat"}, {"createdAt", now}, {"updatedAt", now},
                   {"entries", nlohmann::json::array()}};
    }
    for (auto it = patch.begin(); it != patch.end(); ++it)
        session[it.key()] = it.value();
    if (!session.contains("updatedAt"))
        session["updatedAt"] = now;
    return save(session, err);
}

std::string lookup_agent_task_id(const std::string& chat_session_id)
{
    nlohmann::json session;
    std::string err;
    if (!load(chat_session_id, session, err) || !session.is_object())
        return {};
    return session.value("agent_task_id", std::string{});
}

bool store_agent_task_id(const std::string& chat_session_id, const std::string& agent_task_id, std::string& err)
{
    if (chat_session_id.empty() || agent_task_id.empty()) return true;
    return merge_host_fields(chat_session_id, nlohmann::json{{"agent_task_id", agent_task_id}}, err);
}

bool store_agent_log_path(const std::string& chat_session_id, const std::string& agent_log_path, std::string& err)
{
    if (chat_session_id.empty() || agent_log_path.empty()) return true;
    nlohmann::json session;
    if (!load(chat_session_id, session, err)) return false;
    if (!session.is_object()) {
        const long long now = now_unix_ms();
        session = {{"id", chat_session_id}, {"title", "Chat"}, {"createdAt", now},
                   {"updatedAt", now}, {"entries", nlohmann::json::array()}};
    }
    append_unique_string(session["agent_log_paths"], agent_log_path);
    return save(session, err);
}

DeleteResult remove(const std::string& id, std::string& err)
{
    err.clear();
    DeleteResult result;
    nlohmann::json session;
    if (!load(id, session, err))
        return result;
    std::vector<std::filesystem::path> agent_log_paths;
    if (session.is_object()) {
        result.agent_task_id = session.value("agent_task_id", std::string{});
        agent_log_paths = collect_agent_log_paths(session);
    }
    const std::set<std::string> related_ids =
        collect_related_session_ids(id, result.agent_task_id);
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    nlohmann::json existing;
    bool found = false;
    std::string load_err;
    if (!active_document_store().load(transcript_key(id), existing, found, load_err)) {
        err = load_err;
        return result;
    }
    if (!active_document_store().remove(transcript_key(id), err))
        return result;
    result.removed = true;
    // A missing transcript still leaves memory, logs, and run folders behind.
    // Keep cleaning those even when the visible session document is already gone.

    for (const auto& path : agent_log_paths) {
        std::string log_err;
        (void)delete_session_log_document(id, media::path::path_to_utf8(path.stem()), log_err);
        if (remove_agent_log_file(path))
            ++result.agent_logs_removed;
    }

    for (const auto& related_id : related_ids) {
        std::string sidecar_err;
        if (!delete_session_sidecars(related_id, sidecar_err) && err.empty())
            err = sidecar_err;
        remove_session_prefix_files(related_id);
        result.agent_logs_removed += remove_agent_logs_for_task_id(related_id);
        if (related_id != id) {
            if (agent::session_delete(related_id))
                result.agent_session_removed = true;
        } else {
            result.agent_session_removed = true;
        }
    }
    if (!result.agent_task_id.empty())
        result.agent_session_removed = true;
    return result;
}

bool load_session_memory_document(const std::string& session_id,
                                  nlohmann::json& out_document,
                                  bool& found,
                                  std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    found = false;
    out_document = nullptr;
    if (session_id.empty()) return true;
    return active_document_store().load(memory_key(session_id), out_document, found, err);
}

bool save_session_memory_document(const std::string& session_id,
                                  const nlohmann::json& document,
                                  std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    if (session_id.empty()) {
        err = "missing session id";
        return false;
    }
    if (reject_unconfigured_encryption(active_options(), err))
        return false;
    return active_document_store().save(memory_key(session_id), document, err);
}

bool load_global_memory_document(nlohmann::json& out_document, bool& found, std::string& err)
{
    return load_session_memory_document(k_global_memory_id, out_document, found, err);
}

bool save_global_memory_document(const nlohmann::json& document, std::string& err)
{
    return save_session_memory_document(k_global_memory_id, document, err);
}

bool delete_session_sidecars(const std::string& session_id, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    const std::string id = safe_uri_segment(agent::sanitize_session_id(session_id));
    if (id.empty() || id == "session")
        return true;
    if (!active_document_store().remove_session(id, err))
        return false;
    const std::filesystem::path documents = agent::session_store_dir() / "resources" / "documents";
    std::error_code ec;
    if (std::filesystem::is_directory(documents, ec)) {
        const std::string memory_slug = "session-memory__" + id;
        const std::string log_slug = "session-log__" + id + "__";
        const std::string session_slug = "session__" + id;
        const std::string artifact_slug = "session-artifact__" + id;
        for (const auto& entry : std::filesystem::directory_iterator(documents, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec))
                continue;
            const std::string name = media::path::path_to_utf8(entry.path().filename());
            const bool named = name.rfind(memory_slug, 0) == 0
                || name.rfind(log_slug, 0) == 0
                || name.rfind(session_slug, 0) == 0
                || name.rfind(artifact_slug, 0) == 0;
            if (named)
                std::filesystem::remove(entry.path(), ec);
        }
    }
    return true;
}

bool delete_session_memory_document(const std::string& session_id, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    if (session_id.empty()) return true;
    return active_document_store().remove(memory_key(session_id), err);
}

bool load_session_log_document(const std::string& session_id,
                               const std::string& log_id,
                               nlohmann::json& out_document,
                               bool& found,
                               std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    found = false;
    out_document = nullptr;
    if (session_id.empty() || log_id.empty()) return true;
    return active_document_store().load(log_key(session_id, log_id), out_document, found, err);
}

bool load_agent_final_text(const std::string& session_id,
                           const std::string& log_id,
                           const std::string& fallback_path,
                           std::size_t offset,
                           std::size_t max_bytes,
                           AgentFinalTextSlice& out,
                           bool& found,
                           std::string& err)
{
    out = {};
    found = false;
    err.clear();

    nlohmann::json document;
    bool secure_found = false;
    std::string secure_err;
    if (!session_id.empty() && !log_id.empty() &&
        load_session_log_document(session_id, log_id, document, secure_found, secure_err) &&
        secure_found) {
        found = true;
    } else if (!fallback_path.empty()) {
        const std::filesystem::path path(fallback_path);
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec) && !ec) {
            if (!read_json_file(path, document) || !document.is_object()) {
                err = "agent log is not valid JSON";
                return false;
            }
            found = true;
        }
    }

    if (!found)
        return true;

    std::string final_text;
    if (document.contains("result") && document["result"].is_object() &&
        document["result"].contains("final_text") &&
        document["result"]["final_text"].is_string()) {
        final_text = document["result"]["final_text"].get<std::string>();
    } else if (document.contains("final_text") && document["final_text"].is_string()) {
        final_text = document["final_text"].get<std::string>();
    } else {
        err = "agent log does not contain result.final_text";
        return false;
    }

    out.total_bytes = final_text.size();
    out.offset = std::min(offset, out.total_bytes);
    while (out.offset < out.total_bytes &&
           (static_cast<unsigned char>(final_text[out.offset]) & 0xC0u) == 0x80u) {
        ++out.offset;
    }

    const std::size_t available = out.total_bytes - out.offset;
    std::size_t take = std::min(max_bytes, available);
    while (take > 0 && out.offset + take < out.total_bytes &&
           (static_cast<unsigned char>(final_text[out.offset + take]) & 0xC0u) == 0x80u) {
        --take;
    }
    out.text = final_text.substr(out.offset, take);
    out.truncated = out.offset + take < out.total_bytes;
    return true;
}

bool load_agent_tool_result(const std::string& session_id,
                            const std::string& log_id,
                            const std::string& fallback_path,
                            const std::string& tool_call_id,
                            std::size_t offset,
                            std::size_t max_bytes,
                            AgentToolResultSlice& out,
                            bool& found,
                            std::string& err)
{
    out = {};
    found = false;
    err.clear();
    if (tool_call_id.empty()) {
        err = "missing tool call id";
        return false;
    }

    nlohmann::json document;
    bool secure_found = false;
    std::string secure_err;
    if (!session_id.empty() && !log_id.empty() &&
        load_session_log_document(session_id, log_id, document, secure_found, secure_err) &&
        secure_found) {
        // Secure canonical document wins over a filesystem fallback.
    } else if (!fallback_path.empty()) {
        const std::filesystem::path path(fallback_path);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec)
            return true;
        if (!read_json_file(path, document) || !document.is_object()) {
            err = "agent log is not valid JSON";
            return false;
        }
    } else {
        return true;
    }

    nlohmann::json payload;
    if (document.contains("events") && document["events"].is_array()) {
        for (const auto& event : document["events"]) {
            if (!event.is_object() ||
                event.value("kind", std::string{}) != "tool_result")
                continue;
            nlohmann::json detail = event.value("detail", nlohmann::json::object());
            if (detail.is_string()) {
                try { detail = nlohmann::json::parse(detail.get<std::string>()); }
                catch (...) { continue; }
            }
            if (!detail.is_object() ||
                detail.value("id", std::string{}) != tool_call_id)
                continue;
            out.tool_name = event.value("tool", std::string{});
            payload = detail.contains("envelope") ? detail["envelope"] : detail;
            found = true;
            break;
        }
    }

    // Older logs may have the transcript but no event stream.
    if (!found && document.contains("result") && document["result"].is_object()) {
        const auto& transcript = document["result"].value(
            "transcript", nlohmann::json::object());
        const auto& messages = transcript.value("messages", nlohmann::json::array());
        if (messages.is_array()) {
            for (const auto& message : messages) {
                if (!message.is_object()) continue;
                if (message.value("role", std::string{}) == "assistant" &&
                    message.contains("tool_calls") && message["tool_calls"].is_array()) {
                    for (const auto& call : message["tool_calls"]) {
                        if (!call.is_object() ||
                            call.value("id", std::string{}) != tool_call_id)
                            continue;
                        if (call.contains("function") && call["function"].is_object())
                            out.tool_name = call["function"].value("name", std::string{});
                    }
                }
                if (message.value("role", std::string{}) == "tool" &&
                    message.value("tool_call_id", std::string{}) == tool_call_id) {
                    payload = message.value("content", nlohmann::json{});
                    found = true;
                }
            }
        }
    }
    if (!found)
        return true;

    const std::string serialized = media::llm::agent::detail::safe_json_dump(payload);
    out.total_bytes = serialized.size();
    out.offset = std::min(offset, out.total_bytes);
    while (out.offset < out.total_bytes &&
           (static_cast<unsigned char>(serialized[out.offset]) & 0xC0u) == 0x80u) {
        ++out.offset;
    }
    const std::size_t available = out.total_bytes - out.offset;
    std::size_t take = std::min(max_bytes, available);
    while (take > 0 && out.offset + take < out.total_bytes &&
           (static_cast<unsigned char>(serialized[out.offset + take]) & 0xC0u) == 0x80u) {
        --take;
    }
    out.text = serialized.substr(out.offset, take);
    out.truncated = out.offset + take < out.total_bytes;
    return true;
}

bool save_session_log_document(const std::string& session_id,
                               const std::string& log_id,
                               const nlohmann::json& document,
                               std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    if (session_id.empty() || log_id.empty()) {
        err = "missing session/log id";
        return false;
    }
    if (reject_unconfigured_encryption(active_options(), err))
        return false;
    return active_document_store().save(log_key(session_id, log_id), document, err);
}

std::filesystem::path default_export_dir()
{
    return media::settings::get_config_dir() / "sessions_raw";
}

namespace {

std::filesystem::path resolve_export_dir(const std::filesystem::path& dest_dir)
{
    return dest_dir.empty() ? default_export_dir() : dest_dir;
}

} // namespace

bool dump_session(const std::string& session_id,
                  const std::filesystem::path& dest_dir,
                  std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    auto* sqlite = dynamic_cast<SqliteSessionStore*>(&active_document_store());
    if (!sqlite) {
        err = "sqlite session storage is not active";
        return false;
    }
    return sqlite->dump_session(session_id, resolve_export_dir(dest_dir), err);
}

bool dump_store(const std::filesystem::path& dest_dir, std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    auto* sqlite = dynamic_cast<SqliteSessionStore*>(&active_document_store());
    if (!sqlite) {
        err = "sqlite session storage is not active";
        return false;
    }
    return sqlite->dump_all(resolve_export_dir(dest_dir), err);
}

bool export_session(const std::string& session_id,
                    const std::filesystem::path& dest_dir,
                    std::string& err)
{
    return dump_session(session_id, dest_dir, err);
}

bool export_store(const std::filesystem::path& dest_dir, std::string& err)
{
    return dump_store(dest_dir, err);
}

bool delete_session_log_document(const std::string& session_id,
                                 const std::string& log_id,
                                 std::string& err)
{
    std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
    err.clear();
    if (session_id.empty() || log_id.empty()) return true;
    return active_document_store().remove(log_key(session_id, log_id), err);
}

bool seed_from_agent_session(const std::string& session_id,
                             const std::string& source_session_dir,
                             std::string& err)
{
    err.clear();
    if (session_id.empty()) return true;
    const long long now = now_unix_ms();
    nlohmann::json entries = entries_from_agent_session_file(session_id, source_session_dir, now);
    copy_agent_session_into_default_store(session_id, source_session_dir);
    if (entries.empty()) {
        entries = nlohmann::json::array({{{"id", 1},
                                          {"role", "system"},
                                          {"text", "Realtime voice assistant session."},
                                          {"ts", now}}});
    }
    nlohmann::json session;
    if (!load(session_id, session, err))
        session = nlohmann::json::object();
    if (!session.is_object()) {
        session = {{"id", session_id}, {"title", "Realtime Assistant"}, {"createdAt", now}};
    }
    session["id"] = session_id;
    if (!session.contains("title") || !session["title"].is_string() ||
        session["title"].get<std::string>().empty())
        session["title"] = "Realtime Assistant";
    if (!session.contains("createdAt"))
        session["createdAt"] = now;
    session["updatedAt"] = now;
    session["entries"] = std::move(entries);
    return save(session, err);
}

int remove_agent_run_logs(const std::string& session_id)
{
    return remove_agent_logs_for_task_id(session_id);
}

nlohmann::json query_store(std::string& err)
{
    err.clear();
    nlohmann::json out{
        {"backend", backend_token()},
        {"root", media::path::path_to_generic_utf8(store_dir())},
        {"sessions", nlohmann::json::array()},
        {"sidecars", nlohmann::json::array()},
        {"memoryItems", nlohmann::json::array()},
        {"artifacts", nlohmann::json::array()},
        {"securityItems", nlohmann::json::array()},
    };
    const auto collect_item = [&](const std::string& id, const nlohmann::json& item) {
        if (!item.is_object()) return;
        nlohmann::json row = item;
        row["sessionId"] = id;
        out["memoryItems"].push_back(row);
        const std::string role = item.value("role", std::string{});
        const std::string kind = item.value("kind", std::string{});
        if (role == "security_review" || role == "security_decision" ||
            kind == "security_review" || kind == "security_consent")
            out["securityItems"].push_back(row);
    };
    const auto collect_memory_state = [&](const std::string& id, const nlohmann::json& memory_state) {
        if (!memory_state.is_object()) return;
        const auto items = memory_state.find("items");
        if (items == memory_state.end()) return;
        if (items->is_array()) {
            for (const auto& item : *items)
                collect_item(id, item);
        } else if (items->is_object()) {
            for (const auto& item : items->items())
                collect_item(id, item.value());
        }
    };

    std::vector<std::string> memory_ids;
    std::string memory_err;
    if (list_session_memory_ids(memory_ids, memory_err)) {
        for (const auto& id : memory_ids) {
            nlohmann::json doc;
            bool found = false;
            std::string load_err;
            if (!load_session_memory_document(id, doc, found, load_err) || !found || !doc.is_object())
                continue;
            out["sidecars"].push_back({{"id", id}, {"kind", "session-memory"}});
            collect_memory_state(id, doc.value("memory_state", nlohmann::json::object()));
        }
    }

    const auto metas = list_meta(err);
    if (!err.empty())
        return out;
    for (const auto& meta : metas) {
        const std::string id = meta.value("id", std::string{});
        if (id.empty()) continue;
        if (std::find(memory_ids.begin(), memory_ids.end(), id) == memory_ids.end())
            memory_ids.push_back(id);
        nlohmann::json session;
        std::string load_err;
        if (!load(id, session, load_err) || !session.is_object())
            continue;
        out["sessions"].push_back(meta);
        if (auto it = session.find("memory_state"); it != session.end() && it->is_object()) {
            collect_memory_state(id, *it);
        }
        if (auto items = session.find("items"); items != session.end() && items->is_array()) {
            for (const auto& item : *items)
                collect_item(id, item);
        }
        if (auto artifacts = session.find("artifacts"); artifacts != session.end() && artifacts->is_array()) {
            for (const auto& artifact : *artifacts) {
                nlohmann::json row = artifact;
                if (row.is_object())
                    row["sessionId"] = id;
                out["artifacts"].push_back(std::move(row));
            }
        }
    }
    for (const auto& id : memory_ids) {
        std::vector<std::string> logs;
        std::string log_err;
        {
            std::lock_guard<std::recursive_mutex> lock(session_store_mutex());
            if (!active_document_store().list_ids(SessionDocumentKind::Log, id, logs, log_err))
                continue;
        }
        for (const auto& log_id : logs)
            out["sidecars"].push_back({{"id", id}, {"kind", "session-log"}, {"logId", log_id}});
    }
    out["sessionCount"] = out["sessions"].size();
    out["sidecarCount"] = out["sidecars"].size();
    out["memoryItemCount"] = out["memoryItems"].size();
    out["artifactCount"] = out["artifacts"].size();
    out["securityItemCount"] = out["securityItems"].size();
    return out;
}

PruneResult prune(const PruneOptions& options, std::string& err)
{
    err.clear();
    PruneResult result;
    if (options.keep_latest <= 0)
        return result;
    auto metas = list_meta(err);
    if (!err.empty())
        return result;
    std::sort(metas.begin(), metas.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        return json_i64(a, "updatedAt") > json_i64(b, "updatedAt");
    });
    for (std::size_t i = static_cast<std::size_t>(options.keep_latest); i < metas.size(); ++i) {
        const std::string id = metas[i].value("id", std::string{});
        if (id.empty()) continue;
        std::string rm_err;
        DeleteResult deleted = remove(id, rm_err);
        if (deleted.removed) {
            ++result.sessions_removed;
            ++result.documents_removed;
        } else if (err.empty() && !rm_err.empty()) {
            err = rm_err;
        }
    }
    return result;
}

namespace {

void collect_session_artifact_paths(const nlohmann::json& session,
                                    std::vector<std::string>& out,
                                    std::set<std::string>& seen_lower)
{
    const auto entries = session.find("entries");
    if (entries == session.end() || !entries->is_array())
        return;

    const auto push_path = [&](std::string raw) {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t'))
            raw.erase(raw.begin());
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t'))
            raw.pop_back();
        if (raw.empty())
            return;

        std::string key = raw;
        key = media::strutil::lower_ascii(std::move(key));
        if (!seen_lower.insert(key).second)
            return;
        out.push_back(std::move(raw));
    };

    for (const auto& entry : *entries) {
        if (!entry.is_object())
            continue;
        const std::string role = entry.value("role", std::string{});
        if (role == "file" || role == "image")
            push_path(entry.value("text", std::string{}));
        const auto rp = entry.find("resultPaths");
        if (rp == entry.end() || !rp->is_array())
            continue;
        for (const auto& value : *rp) {
            if (value.is_string())
                push_path(value.get<std::string>());
        }
    }
}

} // namespace

std::vector<std::string> recent_session_artifact_paths(int max_sessions,
                                                       int max_paths,
                                                       std::string& err)
{
    err.clear();
    std::vector<std::string> out;
    if (max_sessions <= 0 || max_paths <= 0)
        return out;

    const auto metas = list_meta(err);
    if (!err.empty())
        return out;

    std::set<std::string> seen_lower;
    int loaded = 0;
    for (const auto& meta : metas) {
        if (loaded >= max_sessions)
            break;
        const std::string id = meta.value("id", std::string{});
        if (id.empty())
            continue;

        nlohmann::json session;
        std::string load_err;
        if (!load(id, session, load_err))
            continue;
        ++loaded;
        collect_session_artifact_paths(session, out, seen_lower);
        if (static_cast<int>(out.size()) >= max_paths)
            break;
    }

    if (static_cast<int>(out.size()) > max_paths)
        out.resize(static_cast<std::size_t>(max_paths));
    return out;
}

} // namespace media::llm::chat_sessions
