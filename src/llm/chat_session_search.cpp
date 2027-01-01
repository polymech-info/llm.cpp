#include "llm/chat_session_store.hpp"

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
constexpr std::size_t k_max_field_chars = 200000;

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

std::string collapse_ws(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    for (unsigned char c : text) {
        if (std::isspace(c)) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

void append_field(std::string& corpus, const std::string& text)
{
    if (text.empty())
        return;
    if (!corpus.empty())
        corpus.push_back('\n');
    if (text.size() > k_max_field_chars)
        corpus.append(text, 0, k_max_field_chars);
    else
        corpus.append(text);
}

void collect_json_text(const nlohmann::json& value, std::string& corpus, int depth)
{
    if (depth > 12)
        return;
    if (value.is_string()) {
        append_field(corpus, value.get<std::string>());
        return;
    }
    if (value.is_array()) {
        for (const auto& item : value)
            collect_json_text(item, corpus, depth + 1);
        return;
    }
    if (!value.is_object())
        return;
    for (const auto& item : value.items()) {
        if (item.key() == "signature" || item.key() == "llmUsage")
            continue;
        collect_json_text(item.value(), corpus, depth + 1);
    }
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
        snippet.text = collapse_ws(hay.substr(0, std::min(hay.size(), k_snippet_before + k_snippet_after)));
        return snippet;
    }
    const std::size_t start = pos > k_snippet_before ? pos - k_snippet_before : 0;
    const std::size_t end = std::min(hay.size(), pos + query.size() + k_snippet_after);
    std::string window = hay.substr(start, end - start);
    if (start > 0)
        window.insert(0, "…");
    if (end < hay.size())
        window.append("…");
    snippet.text = collapse_ws(window);
    const auto mark = find_ci(snippet.text, query);
    if (mark != std::string::npos) {
        snippet.mark_start = static_cast<int>(mark);
        snippet.mark_length = static_cast<int>(query.size());
    }
    return snippet;
}

int source_rank(const std::string& source)
{
    if (source == "title")
        return 0;
    if (source == "transcript")
        return 1;
    if (source == "memory")
        return 2;
    return 3;
}

struct SessionIndex {
    std::string id;
    std::string title;
    long long updated_at = 0;
    std::string agent_task_id;
};

void consider_hit(std::unordered_map<std::string, ChatSearchHit>& best,
                  const SessionIndex& session,
                  const std::string& corpus,
                  const std::string& source,
                  const std::string& query)
{
    if (find_ci(corpus, query) == std::string::npos)
        return;
    const auto snippet = make_snippet(corpus, query);
    ChatSearchHit hit;
    hit.session_id = session.id;
    hit.title = session.title.empty() ? "Chat" : session.title;
    hit.snippet = snippet.text;
    hit.source = source;
    hit.updated_at = session.updated_at;
    hit.mark_start = snippet.mark_start;
    hit.mark_length = snippet.mark_length;
    const auto existing = best.find(session.id);
    if (existing == best.end() || source_rank(source) < source_rank(existing->second.source))
        best[session.id] = std::move(hit);
}

std::string transcript_corpus(const nlohmann::json& session)
{
    std::string corpus;
    if (session.contains("title") && session["title"].is_string())
        append_field(corpus, session["title"].get<std::string>());
    if (session.contains("entries") && session["entries"].is_array()) {
        for (const auto& entry : session["entries"]) {
            if (!entry.is_object())
                continue;
            if (entry.contains("text") && entry["text"].is_string())
                append_field(corpus, entry["text"].get<std::string>());
            if (entry.contains("agentJsonText") && entry["agentJsonText"].is_string())
                append_field(corpus, entry["agentJsonText"].get<std::string>());
            collect_json_text(entry.value("resultPaths", nlohmann::json::array()), corpus, 0);
            collect_json_text(entry.value("contextPaths", nlohmann::json::array()), corpus, 0);
        }
    }
    if (session.contains("agentJsonText") && session["agentJsonText"].is_string())
        append_field(corpus, session["agentJsonText"].get<std::string>());
    collect_json_text(session.value("artifacts", nlohmann::json::array()), corpus, 0);
    return corpus;
}

void search_memory_document(std::unordered_map<std::string, ChatSearchHit>& best,
                            const SessionIndex& session,
                            const std::string& memory_id,
                            const std::string& query)
{
    nlohmann::json document;
    bool found = false;
    std::string err;
    if (!load_session_memory_document(memory_id, document, found, err) || !found)
        return;
    std::string corpus;
    collect_json_text(document, corpus, 0);
    consider_hit(best, session, corpus, "memory", query);
}

void search_log_documents(std::unordered_map<std::string, ChatSearchHit>& best,
                          const SessionIndex& session,
                          const std::string& owner_id,
                          const std::string& query)
{
    std::vector<std::string> log_ids;
    std::string err;
    if (!list_session_log_ids(owner_id, log_ids, err))
        return;
    for (const auto& log_id : log_ids) {
        nlohmann::json document;
        bool found = false;
        std::string load_err;
        if (!load_session_log_document(owner_id, log_id, document, found, load_err) || !found)
            continue;
        std::string corpus;
        collect_json_text(document, corpus, 0);
        consider_hit(best, session, corpus, "log", query);
        if (best.contains(session.id) && best[session.id].source == "title")
            return;
    }
}

} // namespace

std::vector<ChatSearchHit> search_sessions(const std::string& query, int limit, std::string& err)
{
    err.clear();
    std::vector<ChatSearchHit> hits;
    const std::string needle = trim_copy(query);
    if (needle.empty())
        return hits;
    if (limit <= 0)
        limit = k_default_limit;
    if (limit > k_max_limit)
        limit = k_max_limit;

    const auto metas = list_meta(err);
    if (!err.empty())
        return hits;

    std::unordered_map<std::string, SessionIndex> sessions;
    std::unordered_map<std::string, std::string> agent_to_chat;
    for (const auto& meta : metas) {
        SessionIndex row;
        row.id = meta.value("id", std::string{});
        if (row.id.empty())
            continue;
        row.title = meta.value("title", std::string{"Chat"});
        row.updated_at = meta.value("updatedAt", 0LL);
        nlohmann::json session;
        std::string load_err;
        if (load(row.id, session, load_err) && session.is_object()) {
            row.agent_task_id = session.value("agent_task_id", std::string{});
            if (!row.agent_task_id.empty())
                agent_to_chat[row.agent_task_id] = row.id;
        }
        sessions[row.id] = std::move(row);
    }

    std::unordered_map<std::string, ChatSearchHit> best;
    for (auto& [id, row] : sessions) {
        nlohmann::json session;
        std::string load_err;
        if (load(id, session, load_err) && session.is_object()) {
            consider_hit(best, row, row.title, "title", needle);
            consider_hit(best, row, transcript_corpus(session), "transcript", needle);
        } else {
            consider_hit(best, row, row.title, "title", needle);
        }
        search_memory_document(best, row, id, needle);
        search_log_documents(best, row, id, needle);
        if (!row.agent_task_id.empty() && row.agent_task_id != id) {
            search_memory_document(best, row, row.agent_task_id, needle);
            search_log_documents(best, row, row.agent_task_id, needle);
        }
    }

    std::vector<std::string> memory_ids;
    std::string memory_err;
    if (list_session_memory_ids(memory_ids, memory_err)) {
        for (const auto& memory_id : memory_ids) {
            if (sessions.contains(memory_id) || agent_to_chat.contains(memory_id))
                continue;
            SessionIndex orphan;
            orphan.id = memory_id;
            orphan.title = memory_id;
            nlohmann::json document;
            bool found = false;
            std::string load_err;
            if (load_session_memory_document(memory_id, document, found, load_err) && found && document.is_object()) {
                orphan.title = document.value("title", memory_id);
                orphan.updated_at = document.value("updated_at", document.value("updatedAt", 0LL));
            }
            search_memory_document(best, orphan, memory_id, needle);
            search_log_documents(best, orphan, memory_id, needle);
        }
    }

    hits.reserve(best.size());
    for (auto& item : best)
        hits.push_back(std::move(item.second));
    std::sort(hits.begin(), hits.end(), [](const ChatSearchHit& a, const ChatSearchHit& b) {
        if (a.updated_at != b.updated_at)
            return a.updated_at > b.updated_at;
        return a.session_id < b.session_id;
    });
    if (static_cast<int>(hits.size()) > limit)
        hits.resize(static_cast<std::size_t>(limit));
    return hits;
}

nlohmann::json encode_search_hits(const std::vector<ChatSearchHit>& hits)
{
    nlohmann::json rows = nlohmann::json::array();
    for (const auto& hit : hits) {
        rows.push_back({
            {"id", hit.session_id},
            {"title", hit.title},
            {"snippet", hit.snippet},
            {"source", hit.source},
            {"updatedAt", hit.updated_at},
            {"markStart", hit.mark_start},
            {"markLength", hit.mark_length},
        });
    }
    return rows;
}

} // namespace media::llm::chat_sessions
