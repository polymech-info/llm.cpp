// Desktop process that links the node: install the local scan the route calls,
// and the dial hook the chat plugin calls. The plugin does not link the node.

#include "pm/node/library_search.hpp"
#include "pm/node/phone_vfs_client.hpp"
#include "search/host.hpp"
#include "search/library.hpp"
#include "settings/settings_store.hpp"

namespace {
namespace search = media::search;

nlohmann::json scan_local_library(const nlohmann::json& body, std::string& err)
{
    search::LibraryQuery query;
    if (body.contains("query") && body["query"].is_string())
        query.text = body["query"].get<std::string>();
    const std::string kind_text = body.value("kind", std::string{"any"});
    if (!search::library_kind_from(kind_text, query.kind)) {
        err = "kind must be recording, reading, picture, video, or any";
        return {{"ok", false}, {"error", err}};
    }
    query.day = body.value("day", std::string{});
    query.day_from = body.value("from", std::string{});
    query.day_to = body.value("to", std::string{});
    query.include_untranscribed = body.value("include_untranscribed", true);
    query.limit = body.value("limit", 20);
    if (query.limit > 50)
        query.limit = 50;
    query.transcribe = false;
    search::LibraryRoot here;
    here.path = media::settings::get_config_dir();
    here.device = "local";
    here.role = "desktop";
    const search::LibraryResult found = search::search_library(query, {std::move(here)});
    if (!found.ok) {
        err = found.error.empty() ? "library search failed" : found.error;
        return {{"ok", false}, {"error", err}};
    }
    return search::library_result_json(found);
}

std::string mesh_search(std::string_view request_json)
{
    const nlohmann::json body = nlohmann::json::parse(request_json, nullptr, false);
    nlohmann::json hits = nlohmann::json::array();
    nlohmann::json sources = nlohmann::json::array();
    bool complete = true;
    if (!body.is_object())
        return nlohmann::json{{"hits", hits}, {"sources", sources}, {"complete", false}}.dump();
    for (const pm::node::Peer& peer : pm::vfs::phone::peers()) {
        const std::string id = peer.id.empty() ? "peer" : peer.id;
        if (peer.token.empty() || peer.urls.empty()) {
            sources.push_back({{"device", id}, {"status", "offline"}, {"matched", 0}});
            complete = false;
            continue;
        }
        long http = 0;
        std::string response;
        std::string call_err;
        if (!pm::vfs::phone::post_library_search(peer.id, body.dump(), http, response, call_err) || http == 0) {
            sources.push_back({{"device", id}, {"status", "offline"}, {"matched", 0}});
            complete = false;
            continue;
        }
        const char* status = "error";
        if (http == 403)
            status = "denied";
        else if (http == 404)
            status = "unsupported";
        else if (http != 200) {
            sources.push_back({{"device", id}, {"status", status}, {"matched", 0}});
            complete = false;
            continue;
        }
        const nlohmann::json doc = nlohmann::json::parse(response, nullptr, false);
        if (!doc.is_object() || !doc.value("ok", false)) {
            sources.push_back({{"device", id}, {"status", "error"}, {"matched", 0}});
            complete = false;
            continue;
        }
        int matched = 0;
        if (doc.contains("hits") && doc["hits"].is_array()) {
            for (auto hit : doc["hits"]) {
                if (!hit.is_object())
                    continue;
                hit["device"] = id;
                hit.erase("path");
                hits.push_back(std::move(hit));
                ++matched;
            }
        }
        const bool partial = doc.contains("stats") && doc["stats"].is_object()
                             && (doc["stats"].value("scan_truncated", false)
                                 || doc["stats"].value("limit_truncated", false));
        status = partial ? "partial" : "ok";
        if (partial)
            complete = false;
        sources.push_back({{"device", id}, {"status", status}, {"matched", matched}});
    }
    return nlohmann::json{{"hits", std::move(hits)}, {"sources", std::move(sources)}, {"complete", complete}}.dump();
}

struct Install {
    Install()
    {
        pm::node::set_library_scan(&scan_local_library);
        search::host::set_library_mesh(&mesh_search);
    }
};
const Install g_install{};

} // namespace
