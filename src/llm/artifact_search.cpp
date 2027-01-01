#include "llm/chat_session_store.hpp"

#include "core/settings_store.hpp"
#include "string/string_utils.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

namespace media::llm::chat_sessions {
namespace {

constexpr int k_default_limit = 40;
constexpr int k_max_limit = 80;
constexpr std::size_t k_snippet_before = 28;
constexpr std::size_t k_snippet_after = 88;

std::string trim_copy(std::string value)
{
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

char ascii_lower(unsigned char c)
{
    return static_cast<char>(std::tolower(c));
}

std::size_t find_ci(const std::string& hay, const std::string& needle)
{
    if (needle.empty() || hay.size() < needle.size())
        return std::string::npos;
    const auto last = hay.size() - needle.size();
    for (std::size_t i = 0; i <= last; ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (ascii_lower(static_cast<unsigned char>(hay[i + j]))
                != ascii_lower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match)
            return i;
    }
    return std::string::npos;
}

std::string filename_of(const std::string& path)
{
    const auto slash = path.find_last_of("/\\");
    if (slash == std::string::npos)
        return path;
    return path.substr(slash + 1);
}

std::string path_key(std::string path)
{
    while (!path.empty() && (path.back() == '\\' || path.back() == '/'))
        path.pop_back();
    return media::strutil::lower_ascii(std::move(path));
}

struct Snippet {
    std::string text;
    int mark_start = 0;
    int mark_length = 0;
};

Snippet make_snippet(const std::string& hay, const std::string& query)
{
    Snippet snippet;
    const auto pos = find_ci(hay, query);
    if (pos == std::string::npos) {
        snippet.text = hay.substr(0, std::min(hay.size(), k_snippet_before + k_snippet_after));
        return snippet;
    }
    const std::size_t start = pos > k_snippet_before ? pos - k_snippet_before : 0;
    const std::size_t end = std::min(hay.size(), pos + query.size() + k_snippet_after);
    std::string window = hay.substr(start, end - start);
    if (start > 0)
        window.insert(0, "…");
    if (end < hay.size())
        window.append("…");
    snippet.text = std::move(window);
    const auto mark = find_ci(snippet.text, query);
    if (mark != std::string::npos) {
        snippet.mark_start = static_cast<int>(mark);
        snippet.mark_length = static_cast<int>(query.size());
    }
    return snippet;
}

void consider_artifact(std::unordered_map<std::string, ArtifactSearchHit>& best,
                       ArtifactSearchHit hit,
                       const std::string& needle)
{
    const std::string name = filename_of(hit.path);
    const bool name_hit = find_ci(name, needle) != std::string::npos;
    const bool path_hit = find_ci(hit.path, needle) != std::string::npos;
    if (!name_hit && !path_hit)
        return;
    hit.label = hit.label.empty() ? name : hit.label;
    const auto marked = make_snippet(name_hit ? name : hit.path, needle);
    hit.snippet = marked.text;
    hit.mark_start = marked.mark_start;
    hit.mark_length = marked.mark_length;
    const std::string key = path_key(hit.path);
    if (key.empty())
        return;
    const auto existing = best.find(key);
    if (existing == best.end() || hit.updated_at > existing->second.updated_at)
        best[key] = std::move(hit);
}

void collect_session_paths(const nlohmann::json& session, std::vector<std::string>& out)
{
    const auto entries = session.find("entries");
    if (entries == session.end() || !entries->is_array())
        return;
    const auto push_path = [&](std::string raw) {
        raw = trim_copy(std::move(raw));
        if (!raw.empty())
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

void search_xblox_artifacts(std::unordered_map<std::string, ArtifactSearchHit>& best,
                            const std::string& needle)
{
    nlohmann::json doc;
    std::string err;
    if (!media::settings::load_xblox_artifacts(doc, err) || !doc.is_object())
        return;
    const auto items = doc.find("items");
    if (items == doc.end() || !items->is_array())
        return;
    for (const auto& row : *items) {
        if (!row.is_object())
            continue;
        ArtifactSearchHit hit;
        hit.path = trim_copy(row.value("path", std::string{}));
        if (hit.path.empty())
            continue;
        hit.label = trim_copy(row.value("label", std::string{}));
        hit.source = trim_copy(row.value("source", row.value("cli", row.value("src", std::string{"xblox"}))));
        if (hit.source.empty())
            hit.source = "xblox";
        hit.updated_at = row.value("ts", 0LL);
        consider_artifact(best, std::move(hit), needle);
    }
}

void search_session_artifacts(std::unordered_map<std::string, ArtifactSearchHit>& best,
                              const std::string& needle,
                              std::string& err)
{
    const auto metas = list_meta(err);
    if (!err.empty())
        return;
    for (const auto& meta : metas) {
        const std::string id = meta.value("id", std::string{});
        if (id.empty())
            continue;
        nlohmann::json session;
        std::string load_err;
        if (!load(id, session, load_err) || !session.is_object())
            continue;
        std::vector<std::string> paths;
        collect_session_paths(session, paths);
        const std::string title = meta.value("title", std::string{"Chat"});
        const long long updated_at = meta.value("updatedAt", 0LL);
        for (auto& path : paths) {
            ArtifactSearchHit hit;
            hit.path = std::move(path);
            hit.source = "chat";
            hit.session_id = id;
            hit.session_title = title;
            hit.updated_at = updated_at;
            consider_artifact(best, std::move(hit), needle);
        }
    }
}

} // namespace

std::vector<ArtifactSearchHit> search_artifacts(const std::string& query, int limit, std::string& err)
{
    err.clear();
    std::vector<ArtifactSearchHit> hits;
    const std::string needle = trim_copy(query);
    if (needle.empty())
        return hits;
    if (limit <= 0)
        limit = k_default_limit;
    if (limit > k_max_limit)
        limit = k_max_limit;

    std::unordered_map<std::string, ArtifactSearchHit> best;
    search_xblox_artifacts(best, needle);
    search_session_artifacts(best, needle, err);
    if (!err.empty() && best.empty())
        return hits;
    err.clear();

    hits.reserve(best.size());
    for (auto& item : best)
        hits.push_back(std::move(item.second));
    std::sort(hits.begin(), hits.end(), [](const ArtifactSearchHit& a, const ArtifactSearchHit& b) {
        if (a.updated_at != b.updated_at)
            return a.updated_at > b.updated_at;
        return a.path < b.path;
    });
    if (static_cast<int>(hits.size()) > limit)
        hits.resize(static_cast<std::size_t>(limit));
    return hits;
}

nlohmann::json encode_artifact_hits(const std::vector<ArtifactSearchHit>& hits)
{
    nlohmann::json rows = nlohmann::json::array();
    for (const auto& hit : hits) {
        rows.push_back({
            {"path", hit.path},
            {"label", hit.label},
            {"snippet", hit.snippet},
            {"source", hit.source},
            {"sessionId", hit.session_id},
            {"sessionTitle", hit.session_title},
            {"updatedAt", hit.updated_at},
            {"markStart", hit.mark_start},
            {"markLength", hit.mark_length},
        });
    }
    return rows;
}

} // namespace media::llm::chat_sessions
