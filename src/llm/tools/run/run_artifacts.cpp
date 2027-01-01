#include "run_artifacts.hpp"

#include "fs/default_exclude.hpp"
#include "fs/fs_guard.hpp"
#include "fs/path_sanitizer.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace media::llm::run {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t k_default_history_capacity = 4096;
constexpr std::size_t k_default_snapshot_cap = 20000;
constexpr std::size_t k_artifact_cap = 64;
constexpr std::size_t k_enum_budget = 256;
constexpr auto k_idle_timeout = std::chrono::minutes(2);

std::atomic<std::uint64_t> g_anon_seq{1};
std::atomic<std::size_t> g_history_capacity{k_default_history_capacity};
std::atomic<std::size_t> g_snapshot_cap{k_default_snapshot_cap};

std::string lower_ascii(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string sanitize_component(std::string value, std::string_view fallback)
{
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.')
            out.push_back(static_cast<char>(c));
        else
            out.push_back('_');
    }
    while (!out.empty() && out.front() == '.')
        out.erase(out.begin());
    if (out.empty() || out == "." || out == "..")
        return std::string(fallback);
    if (out.size() > 80)
        out.resize(80);
    return out;
}

std::string path_key(const fs::path& p)
{
    auto key = media::path::path_to_generic_utf8(p);
#if defined(_WIN32)
    return lower_ascii(std::move(key));
#else
    return key;
#endif
}

std::string lexical_key(const fs::path& p)
{
    return path_key(p.lexically_normal());
}

bool lexical_inside_key(const std::string& root, const std::string& candidate)
{
    if (root.empty() || candidate.empty())
        return false;
    if (candidate == root)
        return true;
    if (candidate.size() <= root.size())
        return false;
    if (candidate.compare(0, root.size(), root) != 0)
        return false;
    const char sep = candidate[root.size()];
    return sep == '/' || sep == '\\';
}

fs::path canonical_or_absolute(const fs::path& p)
{
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(p, ec);
    if (!ec && !canon.empty())
        return canon;
    ec.clear();
    fs::path abs = fs::absolute(p, ec);
    if (!ec && !abs.empty())
        return abs.lexically_normal();
    return p;
}

bool path_is_inside(const fs::path& root, const fs::path& candidate)
{
    if (root.empty() || candidate.empty())
        return false;
    const fs::path base = canonical_or_absolute(root);
    const fs::path abs = canonical_or_absolute(candidate);
    return lexical_inside_key(path_key(base), path_key(abs));
}

bool roots_overlap(const fs::path& a, const fs::path& b)
{
    return path_is_inside(a, b) || path_is_inside(b, a);
}

bool is_temp_name(const fs::path& p)
{
    const std::string name = lower_ascii(media::path::path_to_utf8(p.filename()));
    if (name.size() >= 4) {
        const auto ext = name.substr(name.size() - 4);
        if (ext == ".tmp" || ext == ".swp")
            return true;
    }
    if (name.size() >= 5 && name.substr(name.size() - 5) == ".temp")
        return true;
    if (name.rfind("~$", 0) == 0)
        return true;
    return false;
}

bool ends_with(const std::string& name, std::string_view suffix)
{
    return name.size() >= suffix.size()
        && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_database_name(const fs::path& p)
{
    const std::string name = lower_ascii(media::path::path_to_utf8(p.filename()));
    return ends_with(name, ".db")
        || ends_with(name, ".sqlite")
        || ends_with(name, ".sqlite3")
        || ends_with(name, ".db-wal")
        || ends_with(name, ".db-shm")
        || ends_with(name, ".db-journal")
        || ends_with(name, ".sqlite-wal")
        || ends_with(name, ".sqlite-shm")
        || ends_with(name, ".sqlite-journal")
        || ends_with(name, ".sqlite3-wal")
        || ends_with(name, ".sqlite3-shm")
        || ends_with(name, ".sqlite3-journal");
}

bool is_capture_dump_name(const fs::path& p)
{
    const std::string name = media::path::path_to_utf8(p.filename());
    if (name.rfind("run-", 0) != 0)
        return false;
    return name.find(".stdout.txt") != std::string::npos
        || name.find(".stderr.txt") != std::string::npos;
}

bool has_excluded_component(const fs::path& path)
{
    for (const auto& part : path) {
        if (media::exclude::is_default_excluded(part))
            return true;
    }
    return false;
}

bool lexical_excluded(const fs::path& path)
{
    return has_excluded_component(path) || is_temp_name(path) || is_database_name(path)
        || is_capture_dump_name(path);
}

fs::path outputs_root(const fs::path& config_dir)
{
    return config_dir / "agent-temp" / "outputs";
}

bool under_outputs_tree(const fs::path& config_dir, const fs::path& path)
{
    if (config_dir.empty())
        return false;
    const auto root = outputs_root(config_dir);
    return path_is_inside(root, path) || path_key(canonical_or_absolute(path)) == path_key(canonical_or_absolute(root));
}

bool config_excluded_entirely(const fs::path& config_dir, const fs::path& path)
{
    if (config_dir.empty() || !path_is_inside(config_dir, path))
        return false;
    const fs::path rel = canonical_or_absolute(path).lexically_relative(canonical_or_absolute(config_dir));
    if (rel.empty())
        return false;
    const auto first = rel.begin();
    if (first == rel.end())
        return false;
    const std::string head = lower_ascii(media::path::path_to_utf8(*first));
    if (head == "logs" || head == "sessions" || head == "sessions_raw" || head == "models"
        || head == "downloads")
        return true;
    auto it = first;
    ++it;
    if (head == "agent-temp" && it != rel.end()) {
        const std::string second = lower_ascii(media::path::path_to_utf8(*it));
        if (second == "run")
            return true;
    }
    return false;
}

bool config_may_traverse(const fs::path& config_dir, const fs::path& path)
{
    if (config_dir.empty() || !path_is_inside(config_dir, path))
        return true;
    if (config_excluded_entirely(config_dir, path))
        return false;
    const auto outputs = outputs_root(config_dir);
    if (path_is_inside(outputs, path) || path_is_inside(path, outputs)
        || path_key(canonical_or_absolute(path)) == path_key(canonical_or_absolute(outputs)))
        return true;
    const fs::path canon = canonical_or_absolute(path);
    const fs::path cfg = canonical_or_absolute(config_dir);
    if (path_key(canon) == path_key(cfg))
        return true;
    if (path_key(canon) == path_key(canonical_or_absolute(config_dir / "agent-temp")))
        return true;
    return false;
}

bool config_may_publish(const fs::path& config_dir,
                        const fs::path& invocation_output,
                        const fs::path& path)
{
    if (config_dir.empty() || !path_is_inside(config_dir, path))
        return true;
    if (!under_outputs_tree(config_dir, path))
        return false;
    if (invocation_output.empty())
        return false;
    return path_is_inside(invocation_output, path)
        || path_key(canonical_or_absolute(path)) == path_key(canonical_or_absolute(invocation_output));
}

#if defined(_WIN32)
struct OpenedArtifact {
    fs::path resolved;
    std::uint64_t bytes = 0;
};

std::optional<OpenedArtifact> open_and_resolve(const fs::path& path)
{
    HANDLE h = ::CreateFileW(
        path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::nullopt;

    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h, &size) || size.QuadPart < 0) {
        ::CloseHandle(h);
        return std::nullopt;
    }

    DWORD need = ::GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED);
    if (need == 0) {
        ::CloseHandle(h);
        return std::nullopt;
    }
    std::wstring buf(need, L'\0');
    const DWORD n = ::GetFinalPathNameByHandleW(h, buf.data(), need, FILE_NAME_NORMALIZED);
    ::CloseHandle(h);
    if (n == 0 || n >= need)
        return std::nullopt;
    buf.resize(n);
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0)
        buf = L"\\\\" + buf.substr(8);
    else if (buf.rfind(L"\\\\?\\", 0) == 0)
        buf.erase(0, 4);

    OpenedArtifact out;
    out.resolved = fs::path(std::move(buf));
    out.bytes = static_cast<std::uint64_t>(size.QuadPart);
    return out;
}
#else
struct OpenedArtifact {
    fs::path resolved;
    std::uint64_t bytes = 0;
};

std::optional<OpenedArtifact> open_and_resolve(const fs::path& path)
{
    std::error_code ec;
    fs::path canon = fs::canonical(path, ec);
    if (ec || canon.empty())
        return std::nullopt;
    OpenedArtifact out;
    out.resolved = std::move(canon);
    out.bytes = fs::file_size(path, ec);
    if (ec)
        out.bytes = 0;
    return out;
}
#endif

struct ValidatedArtifact {
    fs::path resolved_path;
    std::uint64_t bytes = 0;
};

std::optional<ValidatedArtifact> validate_artifact(const fs::path& path,
                                                   const fs::path& allowed_root,
                                                   const fs::path& config_dir,
                                                   const fs::path& invocation_output)
{
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec)
        return std::nullopt;
    if (lexical_excluded(path))
        return std::nullopt;
    if (!config_may_publish(config_dir, invocation_output, path))
        return std::nullopt;
    if (!media::llm::llm_fs_guard_deny_reason(path).empty())
        return std::nullopt;

    const auto opened = open_and_resolve(path);
    if (!opened)
        return std::nullopt;
    if (!path_is_inside(allowed_root, opened->resolved)
        && path_key(opened->resolved) != path_key(canonical_or_absolute(allowed_root)))
        return std::nullopt;
    if (!config_may_publish(config_dir, invocation_output, opened->resolved))
        return std::nullopt;
    if (!media::llm::llm_fs_guard_deny_reason(opened->resolved).empty())
        return std::nullopt;

    ValidatedArtifact out;
    out.resolved_path = opened->resolved;
    out.bytes = opened->bytes;
    return out;
}

struct FileFingerprint {
    fs::path path;
    std::uint64_t size = 0;
    fs::file_time_type mtime{};
};

struct Snapshot {
    std::unordered_map<std::string, FileFingerprint> files;
    bool truncated = false;
    bool incomplete = false;
};

Snapshot walk_snapshot(const fs::path& root,
                       const fs::path& config_dir,
                       const fs::path& invocation_output)
{
    Snapshot snap;
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec) {
        snap.incomplete = true;
        return snap;
    }

    const std::size_t cap = g_snapshot_cap.load(std::memory_order_relaxed);
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
    if (ec) {
        snap.incomplete = true;
        return snap;
    }

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::path p = it->path();
        std::error_code type_ec;
        const bool is_dir = it->is_directory(type_ec);
        if (lexical_excluded(p) || !config_may_traverse(config_dir, p)) {
            if (is_dir && !type_ec)
                it.disable_recursion_pending();
        } else if (!type_ec && it->is_regular_file(type_ec) && !type_ec) {
            if (!config_may_publish(config_dir, invocation_output, p)
                && path_is_inside(config_dir, p)) {
                // Traversable ancestor; not a publishable file.
            } else if (snap.files.size() >= cap) {
                snap.truncated = true;
                break;
            } else {
                FileFingerprint fp;
                fp.path = p;
                std::error_code size_ec;
                fp.size = it->file_size(size_ec);
                if (size_ec) {
                    snap.incomplete = true;
                } else {
                    std::error_code mtime_ec;
                    fp.mtime = it->last_write_time(mtime_ec);
                    if (mtime_ec)
                        snap.incomplete = true;
                    else
                        snap.files.emplace(path_key(p), fp);
                }
            }
        }

        it.increment(ec);
        if (ec) {
            snap.incomplete = true;
            ec.clear();
            if (it == end)
                break;
        }
    }
    return snap;
}

struct WatchEvent {
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point received{};
    FileChangeKind kind = FileChangeKind::Modified;
    fs::path path;
};

struct WatchKey {
    std::string tenant_id;
    std::string account_id;
    std::string session_id;
    std::string root_key;
    bool recursive = true;

    bool operator<(const WatchKey& other) const
    {
        if (tenant_id != other.tenant_id)
            return tenant_id < other.tenant_id;
        if (account_id != other.account_id)
            return account_id < other.account_id;
        if (session_id != other.session_id)
            return session_id < other.session_id;
        if (root_key != other.root_key)
            return root_key < other.root_key;
        return recursive < other.recursive;
    }
};

class RootSubscription {
public:
    RootSubscription(fs::path root,
                     ArtifactRoot::Kind kind,
                     fs::path config_dir,
                     fs::path invocation_output)
        : root_(std::move(root))
        , kind_(kind)
        , config_dir_(std::move(config_dir))
        , invocation_output_(std::move(invocation_output))
        , root_lex_(lexical_key(root_))
        , config_lex_(lexical_key(config_dir_))
        , output_lex_(lexical_key(invocation_output_))
        , watcher_([this](std::vector<FileChange> changes) { on_changes(std::move(changes)); })
    {
    }

    ~RootSubscription()
    {
        stop();
    }

    RootSubscription(const RootSubscription&) = delete;
    RootSubscription& operator=(const RootSubscription&) = delete;

    bool start()
    {
        std::lock_guard<std::mutex> life(life_mtx_);
        std::error_code ec;
        if (!fs::is_directory(root_, ec) || ec)
            return false;
        return watcher_.Watch(root_, true);
    }

    void stop()
    {
        std::lock_guard<std::mutex> life(life_mtx_);
        watcher_.Stop();
    }

    bool live() const noexcept { return watcher_.IsWatching(); }
    const fs::path& root() const { return root_; }
    ArtifactRoot::Kind kind() const { return kind_; }

    std::uint64_t latest_sequence() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return next_sequence_ - 1;
    }

    std::chrono::steady_clock::time_point last_relevant() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return last_relevant_;
    }

    struct HarvestSlice {
        std::vector<WatchEvent> events;
        bool overflow = false;
        bool watch_lost = false;
        bool history_truncated = false;
    };

    HarvestSlice harvest(std::uint64_t first, std::uint64_t last) const
    {
        HarvestSlice slice;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!history_.empty() && first < history_.front().sequence)
            slice.history_truncated = true;
        if (first == 0)
            first = 1;
        for (const auto& ev : history_) {
            if (ev.sequence < first || ev.sequence > last)
                continue;
            if (ev.kind == FileChangeKind::OverflowRescan)
                slice.overflow = true;
            if (ev.kind == FileChangeKind::WatchLost)
                slice.watch_lost = true;
            slice.events.push_back(ev);
        }
        return slice;
    }

private:
    bool keep_event(const FileChange& change) const
    {
        if (change.kind == FileChangeKind::OverflowRescan
            || change.kind == FileChangeKind::WatchLost)
            return true;
        if (change.path.empty())
            return false;
        if (lexical_excluded(change.path))
            return false;
        const std::string key = lexical_key(change.path);
        if (!config_lex_.empty() && lexical_inside_key(config_lex_, key)) {
            if (!output_lex_.empty() && lexical_inside_key(output_lex_, key))
                return true;
            const auto outputs = lexical_key(outputs_root(config_dir_));
            if (lexical_inside_key(outputs, key) || key == outputs)
                return true;
            if (lexical_inside_key(config_lex_, key)
                && (key == config_lex_
                    || key == lexical_key(config_dir_ / "agent-temp")))
                return true;
            return false;
        }
        return true;
    }

    void on_changes(std::vector<FileChange> changes)
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(mtx_);
        const std::size_t cap = std::max<std::size_t>(1, g_history_capacity.load(std::memory_order_relaxed));
        for (auto& change : changes) {
            if (!keep_event(change))
                continue;
            WatchEvent ev;
            ev.sequence = next_sequence_++;
            ev.received = now;
            ev.kind = change.kind;
            ev.path = std::move(change.path);
            last_relevant_ = now;
            history_.push_back(std::move(ev));
            while (history_.size() > cap)
                history_.pop_front();
        }
    }

    fs::path root_;
    ArtifactRoot::Kind kind_;
    fs::path config_dir_;
    fs::path invocation_output_;
    std::string root_lex_;
    std::string config_lex_;
    std::string output_lex_;

    mutable std::mutex mtx_;
    std::deque<WatchEvent> history_;
    std::uint64_t next_sequence_ = 1;
    std::chrono::steady_clock::time_point last_relevant_{};

    std::mutex life_mtx_;
    FileWatcher watcher_;
};

struct CachedSubscription {
    std::shared_ptr<RootSubscription> sub;
    int holders = 0;
    bool anonymous = false;
    std::chrono::steady_clock::time_point last_use{};
};

class SessionWatchCache {
public:
    std::shared_ptr<RootSubscription> acquire(const WatchKey& key,
                                              const fs::path& root,
                                              ArtifactRoot::Kind kind,
                                              const fs::path& config_dir,
                                              const fs::path& invocation_output,
                                              bool anonymous)
    {
        std::shared_ptr<RootSubscription> sub;
        std::shared_ptr<RootSubscription> stale;
        bool start_needed = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            purge_idle_locked();
            auto& slot = slots_[key];
            if (!slot.sub || !slot.sub->live()) {
                stale = std::move(slot.sub);
                slot.sub = std::make_shared<RootSubscription>(root, kind, config_dir, invocation_output);
                start_needed = true;
            }
            ++slot.holders;
            slot.anonymous = anonymous;
            slot.last_use = std::chrono::steady_clock::now();
            sub = slot.sub;
        }
        if (stale)
            stale->stop();
        if (start_needed)
            sub->start();
        return sub;
    }

    void release(const std::shared_ptr<RootSubscription>& sub)
    {
        if (!sub)
            return;
        std::shared_ptr<RootSubscription> drop;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto it = slots_.begin(); it != slots_.end(); ++it) {
                if (it->second.sub != sub)
                    continue;
                if (it->second.holders > 0)
                    --it->second.holders;
                it->second.last_use = std::chrono::steady_clock::now();
                if (it->second.holders <= 0 && it->second.anonymous) {
                    drop = it->second.sub;
                    slots_.erase(it);
                }
                break;
            }
            if (!drop)
                purge_idle_locked();
        }
        if (drop)
            drop->stop();
    }

    void end_session(const std::string& tenant_id,
                     const std::string& account_id,
                     const std::string& session_id)
    {
        std::vector<std::shared_ptr<RootSubscription>> drop;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto it = slots_.begin(); it != slots_.end();) {
                if (it->first.tenant_id == tenant_id
                    && it->first.account_id == account_id
                    && it->first.session_id == session_id
                    && it->second.holders <= 0) {
                    drop.push_back(it->second.sub);
                    it = slots_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& sub : drop) {
            if (sub)
                sub->stop();
        }
    }

    void reset()
    {
        std::vector<std::shared_ptr<RootSubscription>> drop;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& [key, slot] : slots_)
                drop.push_back(slot.sub);
            slots_.clear();
        }
        for (auto& sub : drop) {
            if (sub)
                sub->stop();
        }
    }

private:
    void purge_idle_locked()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = slots_.begin(); it != slots_.end();) {
            if (it->second.holders <= 0
                && it->second.last_use.time_since_epoch().count() != 0
                && (it->second.anonymous || now - it->second.last_use > k_idle_timeout)) {
                auto sub = it->second.sub;
                it = slots_.erase(it);
                if (sub) {
                    // Stop outside? We are under cache mutex. Collect and stop after.
                    pending_stop_.push_back(std::move(sub));
                }
            } else {
                ++it;
            }
        }
    }

public:
    void flush_pending_stops()
    {
        std::vector<std::shared_ptr<RootSubscription>> drop;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            drop.swap(pending_stop_);
        }
        for (auto& sub : drop) {
            if (sub)
                sub->stop();
        }
    }

private:
    std::mutex mtx_;
    std::map<WatchKey, CachedSubscription> slots_;
    std::vector<std::shared_ptr<RootSubscription>> pending_stop_;
};

SessionWatchCache& cache()
{
    static SessionWatchCache c;
    return c;
}

struct ActiveRun {
    RunIdentity identity;
    fs::path cwd;
    fs::path output_dir;
    bool overlapping = false;
};

class ActiveRunRegistry {
public:
    void begin(const ActiveRun& run)
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& existing : runs_) {
            if (roots_overlap(existing.cwd, run.cwd)
                || roots_overlap(existing.output_dir, run.output_dir)
                || roots_overlap(existing.cwd, run.output_dir)
                || roots_overlap(existing.output_dir, run.cwd)) {
                existing.overlapping = true;
            }
        }
        ActiveRun stored = run;
        for (const auto& existing : runs_) {
            if (roots_overlap(existing.cwd, run.cwd)
                || roots_overlap(existing.output_dir, run.output_dir)
                || roots_overlap(existing.cwd, run.output_dir)
                || roots_overlap(existing.output_dir, run.cwd)) {
                stored.overlapping = true;
                break;
            }
        }
        runs_.push_back(std::move(stored));
    }

    bool overlapping(const std::string& invocation_id) const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& run : runs_) {
            if (run.identity.invocation_id == invocation_id)
                return run.overlapping;
        }
        return false;
    }

    bool invocation_taken(const std::string& invocation_id) const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& run : runs_) {
            if (run.identity.invocation_id == invocation_id)
                return true;
        }
        return false;
    }

    void finish(const std::string& invocation_id)
    {
        std::lock_guard<std::mutex> lk(mtx_);
        runs_.erase(std::remove_if(runs_.begin(), runs_.end(), [&](const ActiveRun& run) {
            return run.identity.invocation_id == invocation_id;
        }), runs_.end());
    }

    void reset()
    {
        std::lock_guard<std::mutex> lk(mtx_);
        runs_.clear();
    }

private:
    mutable std::mutex mtx_;
    std::vector<ActiveRun> runs_;
};

ActiveRunRegistry& registry()
{
    static ActiveRunRegistry r;
    return r;
}

RunIdentity normalize_identity(RunIdentity identity)
{
    if (identity.tenant_id.empty())
        identity.tenant_id = "local";
    if (identity.account_id.empty())
        identity.account_id = "local";
    if (identity.invocation_id.empty() || registry().invocation_taken(identity.invocation_id))
        identity.invocation_id = "inv-" + std::to_string(g_anon_seq.fetch_add(1, std::memory_order_relaxed));
    if (identity.session_id.empty())
        identity.session_id = "anon-" + identity.invocation_id;
    return identity;
}

bool enumerate_incoming_dir(const fs::path& dir,
                            const fs::path& allowed_root,
                            const fs::path& config_dir,
                            const fs::path& invocation_output,
                            std::vector<fs::path>& out,
                            std::size_t& budget,
                            bool& incomplete)
{
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec)
        return true;
    fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec);
    if (ec) {
        incomplete = true;
        return true;
    }
    const fs::recursive_directory_iterator end;
    while (it != end) {
        if (budget == 0) {
            incomplete = true;
            return false;
        }
        const fs::path p = it->path();
        std::error_code type_ec;
        if (lexical_excluded(p) || !config_may_traverse(config_dir, p)) {
            if (it->is_directory(type_ec) && !type_ec)
                it.disable_recursion_pending();
        } else if (validate_artifact(p, allowed_root, config_dir, invocation_output)) {
            out.push_back(p);
            --budget;
        }
        it.increment(ec);
        if (ec) {
            incomplete = true;
            ec.clear();
            if (it == end)
                break;
        }
    }
    return true;
}

} // namespace

struct HeldRoot {
    ArtifactRoot::Kind kind = ArtifactRoot::Kind::Cwd;
    fs::path path;
    std::shared_ptr<RootSubscription> sub;
    std::uint64_t first_sequence = 1;
    Snapshot baseline;
    bool used_snapshot = false;
    CollectionMode mode = CollectionMode::Unavailable;
};

struct RunArtifactScope::State {
    RunIdentity identity;
    fs::path cwd;
    fs::path config_dir;
    fs::path output_dir;
    HarvestTiming timing;
    std::vector<HeldRoot> roots;
    bool anonymous = false;
    bool registered = false;
};

RunArtifactScope::RunArtifactScope() = default;

RunArtifactScope::RunArtifactScope(std::unique_ptr<State> state)
    : state_(std::move(state))
{
}

RunArtifactScope::RunArtifactScope(RunArtifactScope&& other) noexcept
    : state_(std::move(other.state_))
    , finished_(other.finished_)
{
    other.finished_ = true;
}

RunArtifactScope& RunArtifactScope::operator=(RunArtifactScope&& other) noexcept
{
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
        finished_ = other.finished_;
        other.finished_ = true;
    }
    return *this;
}

RunArtifactScope::~RunArtifactScope()
{
    release();
}

void RunArtifactScope::release() noexcept
{
    if (!state_)
        return;
    for (auto& root : state_->roots)
        cache().release(root.sub);
    cache().flush_pending_stops();
    if (state_->registered)
        registry().finish(state_->identity.invocation_id);
    state_.reset();
}

const fs::path& RunArtifactScope::output_dir() const noexcept
{
    static const fs::path empty;
    return state_ ? state_->output_dir : empty;
}

const RunIdentity& RunArtifactScope::identity() const noexcept
{
    static const RunIdentity empty;
    return state_ ? state_->identity : empty;
}

fs::path run_invocation_output_dir(const RunIdentity& identity, const fs::path& config_dir)
{
    if (config_dir.empty())
        return {};
    RunIdentity id = identity;
    if (id.tenant_id.empty())
        id.tenant_id = "local";
    if (id.account_id.empty())
        id.account_id = "local";
    if (id.session_id.empty())
        id.session_id = "session";
    if (id.invocation_id.empty())
        id.invocation_id = "invocation";
    return config_dir / "agent-temp" / "outputs"
        / sanitize_component(id.tenant_id, "local")
        / sanitize_component(id.account_id, "local")
        / sanitize_component(id.session_id, "session")
        / sanitize_component(id.invocation_id, "invocation");
}

const char* attribution_token(ArtifactAttribution attribution) noexcept
{
    switch (attribution) {
        case ArtifactAttribution::Explicit:           return "explicit";
        case ArtifactAttribution::InvocationOutput:   return "invocation_output";
        case ArtifactAttribution::ProcessCorrelated:  return "process_correlated";
        case ArtifactAttribution::WorkspaceInferred:  return "workspace_inferred";
        case ArtifactAttribution::Ambiguous:          return "ambiguous";
    }
    return "workspace_inferred";
}

RunArtifactScope RunArtifactScope::begin(std::string session_id,
                                         std::string invocation_id,
                                         fs::path cwd,
                                         fs::path config_dir,
                                         HarvestTiming timing)
{
    RunIdentity identity;
    identity.session_id = std::move(session_id);
    identity.invocation_id = std::move(invocation_id);
    return begin(std::move(identity), std::move(cwd), std::move(config_dir), timing);
}

RunArtifactScope RunArtifactScope::begin(RunIdentity identity,
                                         fs::path cwd,
                                         fs::path config_dir,
                                         HarvestTiming timing)
{
    auto state = std::make_unique<State>();
    state->anonymous = identity.session_id.empty();
    state->identity = normalize_identity(std::move(identity));
    state->cwd = cwd.empty() ? fs::path{} : canonical_or_absolute(cwd);
    state->config_dir = config_dir.empty() ? fs::path{} : canonical_or_absolute(config_dir);
    state->timing = timing;
    state->output_dir = run_invocation_output_dir(state->identity, state->config_dir);
    if (!state->output_dir.empty()) {
        std::error_code ec;
        fs::create_directories(state->output_dir, ec);
    }

    registry().begin(ActiveRun{state->identity, state->cwd, state->output_dir, false});
    state->registered = true;

    auto add_root = [&](const fs::path& path, ArtifactRoot::Kind kind) {
        if (path.empty())
            return;
        std::error_code ec;
        if (!fs::is_directory(path, ec) || ec)
            return;
        for (const auto& existing : state->roots) {
            if (path_key(existing.path) == path_key(path))
                return;
        }
        HeldRoot held;
        held.kind = kind;
        held.path = canonical_or_absolute(path);
        WatchKey key{
            state->identity.tenant_id,
            state->identity.account_id,
            state->identity.session_id,
            path_key(held.path),
            true,
        };
        held.sub = cache().acquire(key, held.path, kind, state->config_dir, state->output_dir, state->anonymous);
        cache().flush_pending_stops();
        held.first_sequence = held.sub ? held.sub->latest_sequence() + 1 : 1;
        if (held.sub && held.sub->live()) {
            held.mode = CollectionMode::Live;
        } else {
            held.used_snapshot = true;
            held.mode = CollectionMode::Snapshot;
            held.baseline = walk_snapshot(held.path, state->config_dir, state->output_dir);
        }
        state->roots.push_back(std::move(held));
    };

    add_root(state->cwd, ArtifactRoot::Kind::Cwd);
    add_root(state->output_dir, ArtifactRoot::Kind::InvocationOutput);

    return RunArtifactScope(std::move(state));
}

ArtifactHarvest RunArtifactScope::finish()
{
    ArtifactHarvest harvest;
    if (!state_ || finished_)
        return harvest;
    finished_ = true;
    harvest.overlapping = registry().overlapping(state_->identity.invocation_id);

    const bool has_live = std::any_of(state_->roots.begin(), state_->roots.end(), [](const HeldRoot& root) {
        return root.mode == CollectionMode::Live;
    });

    if (has_live) {
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + state_->timing.maximum_wait;
        if (state_->timing.initial_wait.count() > 0)
            std::this_thread::sleep_for(state_->timing.initial_wait);

        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            auto last = started;
            for (const auto& root : state_->roots) {
                if (!root.sub)
                    continue;
                const auto t = root.sub->last_relevant();
                if (t > last)
                    last = t;
            }
            if (now - last >= state_->timing.quiet_period)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    std::unordered_set<std::string> seen;
    struct Candidate {
        fs::path path;
        std::size_t root_index = 0;
        std::string change;
        fs::file_time_type mtime{};
    };
    std::vector<Candidate> candidates;
    std::unordered_set<std::string> incoming_dirs;
    std::size_t enum_budget = k_enum_budget;

    auto consider = [&](const fs::path& path, std::size_t root_index, const std::string& change) {
        const std::string key = path_key(canonical_or_absolute(path));
        if (!seen.insert(key).second)
            return;
        Candidate c;
        c.path = path;
        c.root_index = root_index;
        c.change = change;
        std::error_code ec;
        c.mtime = fs::last_write_time(path, ec);
        candidates.push_back(std::move(c));
    };

    for (std::size_t i = 0; i < state_->roots.size(); ++i) {
        auto& held = state_->roots[i];
        RootReport report;
        report.root = held.kind;
        report.mode = held.mode;

        if (held.sub && held.mode == CollectionMode::Live) {
            const auto last = held.sub->latest_sequence();
            auto slice = held.sub->harvest(held.first_sequence, last);
            report.overflow = slice.overflow;
            report.watch_lost = slice.watch_lost;
            report.history_truncated = slice.history_truncated;
            if (slice.overflow || slice.watch_lost || slice.history_truncated)
                report.incomplete = true;

            for (const auto& ev : slice.events) {
                if (ev.kind == FileChangeKind::OverflowRescan
                    || ev.kind == FileChangeKind::WatchLost
                    || ev.kind == FileChangeKind::Removed
                    || ev.kind == FileChangeKind::RenamedOld)
                    continue;
                std::error_code ec;
                if (fs::is_directory(ev.path, ec) && !ec) {
                    if (ev.kind != FileChangeKind::Added && ev.kind != FileChangeKind::RenamedNew)
                        continue;
                    const std::string dir_key = path_key(canonical_or_absolute(ev.path));
                    bool covered = false;
                    for (const auto& parent : incoming_dirs) {
                        if (lexical_inside_key(parent, dir_key) && parent != dir_key) {
                            covered = true;
                            break;
                        }
                    }
                    if (covered || !incoming_dirs.insert(dir_key).second)
                        continue;
                    std::vector<fs::path> children;
                    bool enum_incomplete = false;
                    enumerate_incoming_dir(ev.path, held.path, state_->config_dir, state_->output_dir,
                                           children, enum_budget, enum_incomplete);
                    if (enum_incomplete)
                        report.incomplete = true;
                    for (const auto& child : children)
                        consider(child, i, "created");
                    continue;
                }
                const char* change = (ev.kind == FileChangeKind::Modified) ? "rewritten" : "created";
                consider(ev.path, i, change);
            }
        }

        if (held.used_snapshot) {
            Snapshot after = walk_snapshot(held.path, state_->config_dir, state_->output_dir);
            report.snapshot_truncated = held.baseline.truncated || after.truncated;
            if (held.baseline.incomplete || after.incomplete || report.snapshot_truncated)
                report.incomplete = true;

            for (const auto& [key, fp] : after.files) {
                auto it = held.baseline.files.find(key);
                if (it == held.baseline.files.end()) {
                    if (held.baseline.truncated || held.baseline.incomplete)
                        continue;
                    consider(fp.path, i, "created");
                    continue;
                }
                if (it->second.size != fp.size || it->second.mtime != fp.mtime)
                    consider(fp.path, i, "rewritten");
            }
        }

        if (report.incomplete)
            harvest.incomplete = true;
        harvest.roots.push_back(report);
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.mtime > b.mtime;
    });

    for (const auto& cand : candidates) {
        if (cand.root_index >= state_->roots.size())
            continue;
        const auto& held = state_->roots[cand.root_index];
        const auto validated = validate_artifact(cand.path, held.path, state_->config_dir, state_->output_dir);
        if (!validated)
            continue;
        if (harvest.files.size() >= k_artifact_cap) {
            harvest.truncated = true;
            break;
        }
        HarvestedArtifact art;
        art.path = validated->resolved_path;
        art.bytes = validated->bytes;
        art.root = held.kind;
        art.change = cand.change;
        if (held.kind == ArtifactRoot::Kind::InvocationOutput
            || path_is_inside(state_->output_dir, art.path))
            art.attribution = attribution_token(ArtifactAttribution::InvocationOutput);
        else if (harvest.overlapping)
            art.attribution = attribution_token(ArtifactAttribution::Ambiguous);
        else
            art.attribution = attribution_token(ArtifactAttribution::WorkspaceInferred);
        harvest.files.push_back(std::move(art));
    }

    release();
    return harvest;
}

void attach_run_artifacts(nlohmann::json& envelope, const ArtifactHarvest& harvest)
{
    nlohmann::json results = envelope.contains("results") && envelope["results"].is_array()
        ? envelope["results"]
        : nlohmann::json::array();

    std::unordered_set<std::string> existing;
    for (const auto& row : results) {
        const auto path = row.value("output_path", row.value("path", std::string{}));
        if (!path.empty())
            existing.insert(lower_ascii(path));
    }

    for (const auto& file : harvest.files) {
        const std::string path = media::path::path_to_generic_utf8(file.path);
        if (!existing.insert(lower_ascii(path)).second)
            continue;
        const char* root = "cwd";
        if (file.root == ArtifactRoot::Kind::ConfigDir)
            root = "config_dir";
        else if (file.root == ArtifactRoot::Kind::InvocationOutput)
            root = "invocation_output";
        results.push_back({
            {"path", path},
            {"output_path", path},
            {"ok", true},
            {"result", {
                {"bytes", file.bytes},
                {"source", "run"},
                {"attribution", file.attribution},
                {"change", file.change},
                {"root", root},
            }},
        });
    }
    envelope["results"] = std::move(results);
    envelope["artifacts_truncated"] = harvest.truncated;
    envelope["artifacts_incomplete"] = harvest.incomplete;
    if (harvest.incomplete || harvest.truncated || harvest.overlapping) {
        nlohmann::json diagnostics = nlohmann::json::array();
        for (const auto& root : harvest.roots) {
            const char* mode = "unavailable";
            switch (root.mode) {
                case CollectionMode::Live: mode = "live"; break;
                case CollectionMode::Snapshot: mode = "snapshot"; break;
                case CollectionMode::Hybrid: mode = "hybrid"; break;
                case CollectionMode::Unavailable: mode = "unavailable"; break;
            }
            const char* kind = "cwd";
            if (root.root == ArtifactRoot::Kind::ConfigDir)
                kind = "config_dir";
            else if (root.root == ArtifactRoot::Kind::InvocationOutput)
                kind = "invocation_output";
            diagnostics.push_back({
                {"root", kind},
                {"mode", mode},
                {"overflow", root.overflow},
                {"watch_lost", root.watch_lost},
                {"snapshot_truncated", root.snapshot_truncated},
                {"history_truncated", root.history_truncated},
                {"incomplete", root.incomplete},
            });
        }
        envelope["artifact_diagnostics"] = std::move(diagnostics);
        envelope["artifacts_overlapping"] = harvest.overlapping;
    }
}

void end_run_artifact_session(const std::string& tenant_id,
                              const std::string& account_id,
                              const std::string& session_id)
{
    cache().end_session(tenant_id.empty() ? "local" : tenant_id,
                        account_id.empty() ? "local" : account_id,
                        session_id);
}

void reset_run_artifact_cache_for_test()
{
    cache().reset();
    registry().reset();
}

void set_watch_history_capacity_for_test(std::size_t capacity)
{
    g_history_capacity.store(capacity == 0 ? k_default_history_capacity : capacity,
                             std::memory_order_relaxed);
}

void set_snapshot_walk_cap_for_test(std::size_t cap)
{
    g_snapshot_cap.store(cap == 0 ? k_default_snapshot_cap : cap, std::memory_order_relaxed);
}

} // namespace media::llm::run
