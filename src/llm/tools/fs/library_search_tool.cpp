// library_search is its own translation unit so the phone agent can link it
// without the desktop document index in search_tools.cpp.
#include "llm/tools/fs/FsTools.hpp"

#include "core/cli_cancel.hpp"
#include "fs/path_sanitizer.hpp"
#include "search/host.hpp"
#include "search/library.hpp"
#include "settings/settings_store.hpp"

#if defined(__ANDROID__)
#include "pm/node/library_search.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace media::llm::path::detail {
namespace {

namespace fs = std::filesystem;

std::string library_lower(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

void sort_hits_newest(nlohmann::json& hits)
{
    if (!hits.is_array() || hits.size() < 2)
        return;
    std::stable_sort(hits.begin(), hits.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        const auto when = [](const nlohmann::json& hit) {
            return hit.is_object() ? hit.value("when_ms", static_cast<std::int64_t>(0)) : static_cast<std::int64_t>(0);
        };
        const auto left = when(a);
        const auto right = when(b);
        if (left != right)
            return left > right;
        const auto title = [](const nlohmann::json& hit) {
            return hit.is_object() ? hit.value("title", std::string{}) : std::string{};
        };
        return title(a) < title(b);
    });
}

bool same_device(const std::string& want, const std::string& device, const std::string& role)
{
    if (want.empty())
        return true;
    const std::string needle = library_lower(want);
    return needle == library_lower(device) || needle == library_lower(role);
}

nlohmann::json scan_local_library(const nlohmann::json& body, std::string& err)
{
    media::search::LibraryQuery query;
    if (body.contains("query") && body["query"].is_string())
        query.text = body["query"].get<std::string>();
    const std::string kind_text = body.value("kind", std::string{"any"});
    if (!media::search::library_kind_from(kind_text, query.kind)) {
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
    media::search::LibraryRoot here;
    here.path = media::settings::get_config_dir();
    here.device = "local";
#if defined(__ANDROID__)
    here.role = "phone";
#else
    here.role = "desktop";
#endif
    const media::search::LibraryResult found = media::search::search_library(query, {std::move(here)});
    if (!found.ok) {
        err = found.error.empty() ? "library search failed" : found.error;
        return {{"ok", false}, {"error", err}};
    }
    return media::search::library_result_json(found);
}

#if defined(__ANDROID__)
struct InstallLibraryScan {
    InstallLibraryScan() { pm::node::set_library_scan(&scan_local_library); }
};
const InstallLibraryScan g_install_library_scan{};
#endif

std::string arg_string(const nlohmann::json& args, const char* key, std::string fallback = {})
{
    if (!args.is_object() || !args.contains(key) || !args[key].is_string())
        return fallback;
    return args[key].get<std::string>();
}

} // namespace

std::string calendar_day(int day_offset)
{
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    local.tm_mday += day_offset;
    std::mktime(&local);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
    return buf;
}

std::string absolute_day(const std::string& day)
{
    if (day == "today")
        return calendar_day(0);
    if (day == "yesterday")
        return calendar_day(-1);
    return day;
}

ExecuteResult do_library_search(const nlohmann::json& args)
{
    media::search::LibraryQuery query;
    if (const auto text = get_nonempty_string(args, "query"))
        query.text = *text;
    const std::string kind_text = arg_string(args, "kind", "any");
    if (!media::search::library_kind_from(kind_text, query.kind))
        return fatal("library_search: kind must be recording, reading, picture, video, or any");
    query.day = arg_string(args, "day");
    query.day_from = arg_string(args, "from");
    if (query.day_from.empty())
        query.day_from = arg_string(args, "day_from");
    query.day_to = arg_string(args, "to");
    if (query.day_to.empty())
        query.day_to = arg_string(args, "day_to");
    query.limit = 20;
    if (args.contains("limit") && args["limit"].is_number_integer())
        query.limit = args["limit"].get<int>();
    if (query.limit > 50)
        query.limit = 50;
    if (args.contains("include_untranscribed") && args["include_untranscribed"].is_boolean())
        query.include_untranscribed = args["include_untranscribed"].get<bool>();
    if (args.contains("transcribe") && args["transcribe"].is_boolean())
        query.transcribe = args["transcribe"].get<bool>();
    query.cancel_requested = [] {
        media::cli::yield_to_interrupt();
        return media::cli::cancel_requested();
    };
    query.day = absolute_day(query.day);
    query.day_from = absolute_day(query.day_from);
    query.day_to = absolute_day(query.day_to);

    std::string where = library_lower(arg_string(args, "where", "here"));
    if (where == "local")
        where = "here";
    if (where != "here" && where != "peers" && where != "all")
        return fatal("library_search: where must be here, peers, or all");
    const std::string device = arg_string(args, "device");

    std::vector<media::search::LibraryRoot> roots;
    std::string peer_note;
    if (where != "peers") {
        media::search::LibraryRoot here;
        here.path = media::settings::get_config_dir();
        here.device = "local";
#if defined(__ANDROID__)
        here.role = "phone";
#else
        here.role = "desktop";
#endif
        roots.push_back(std::move(here));
        for (const std::string& raw : get_string_array(args, "roots")) {
            const std::string resolved = resolve_tool_path_string(raw);
            const std::string denied = llm_path_fs_deny(resolved);
            if (!denied.empty())
                return fatal("library_search: " + denied);
            media::search::LibraryRoot extra;
            extra.path = media::path::path_from_utf8(resolved);
            extra.device = "local";
            extra.role = roots.front().role;
            roots.push_back(std::move(extra));
        }
    }
    if (where != "here") {
        for (const media::search::host::LibraryPeer& peer : media::search::host::library_peers()) {
            if (peer.root.empty())
                continue;
            media::search::LibraryRoot row;
            row.path = peer.root;
            row.device = peer.device.empty() ? "peer" : peer.device;
            row.role = peer.role.empty() ? "local" : peer.role;
            roots.push_back(std::move(row));
        }
    }
    if (!device.empty()) {
        std::vector<media::search::LibraryRoot> kept;
        for (auto& root : roots) {
            if (same_device(device, root.device, root.role))
                kept.push_back(std::move(root));
        }
        roots = std::move(kept);
    }
    nlohmann::json payload = {
        {"tool", "library_search"},
        {"hits", nlohmann::json::array()},
        {"stats", {{"transcribe", query.transcribe ? "not_run" : "not_requested"}}},
    };
    nlohmann::json sources = nlohmann::json::array();
    bool complete = true;
    if (!roots.empty()) {
        const media::search::LibraryResult found = media::search::search_library(query, roots);
        if (!found.ok)
            return fatal(found.error.empty() ? "library_search: failed" : found.error);
        payload = media::search::library_result_json(found);
        payload["tool"] = "library_search";
        const int local_matched = payload.contains("hits") && payload["hits"].is_array()
                                      ? static_cast<int>(payload["hits"].size())
                                      : 0;
        sources.push_back({{"device", "local"}, {"status", "ok"}, {"matched", local_matched}});
    }
    if (where != "here") {
        const nlohmann::json remote_body = {
            {"query", query.text},
            {"kind", kind_text},
            {"day", query.day},
            {"from", query.day_from},
            {"to", query.day_to},
            {"include_untranscribed", query.include_untranscribed},
            {"limit", query.limit},
        };
        const std::string mesh = media::search::host::library_mesh(remote_body.dump());
        const nlohmann::json doc = nlohmann::json::parse(mesh.empty() ? "{}" : mesh, nullptr, false);
        if (doc.is_object()) {
            if (doc.contains("hits") && doc["hits"].is_array() && payload["hits"].is_array()) {
                for (const auto& hit : doc["hits"]) {
                    if (hit.is_object())
                        payload["hits"].push_back(hit);
                }
            }
            if (doc.contains("sources") && doc["sources"].is_array()) {
                for (const auto& source : doc["sources"])
                    sources.push_back(source);
            }
            if (doc.contains("complete") && doc["complete"].is_boolean() && !doc["complete"].get<bool>())
                complete = false;
        }
    }
    sort_hits_newest(payload["hits"]);
    int peers = 0;
    bool any_ok = false;
    bool any_denied = false;
    bool any_offline = false;
    for (const auto& source : sources) {
        if (!source.is_object() || source.value("device", std::string{}) == "local")
            continue;
        ++peers;
        const std::string status = source.value("status", std::string{});
        if (status == "ok" || status == "partial")
            any_ok = true;
        else if (status == "denied")
            any_denied = true;
        else
            any_offline = true;
    }
    if (!payload["stats"].is_object())
        payload["stats"] = nlohmann::json::object();
    payload["stats"]["peers"] = peers;
    payload["sources"] = std::move(sources);
    payload["complete"] = complete;
    const bool any_hit = payload["hits"].is_array() && !payload["hits"].empty();
    if (!any_hit && peers == 0 && roots.empty()) {
        payload["note"] = peer_note.empty()
            ? "No paired library is connected."
            : peer_note;
    } else if (!any_hit && !any_ok && any_denied && !any_offline) {
        payload["note"] = "Library search is off on the paired device.";
    } else if (!any_hit && !any_ok && any_offline && !any_denied) {
        payload["note"] = "The paired device could not be reached.";
    } else if (!peer_note.empty()) {
        payload["note"] = peer_note;
    }
    // Harness-only. Unset in normal use. Appends up to four hit objects so a
    // loopback turn can remember a paired device and its get route.
    if (const char* raw = std::getenv("TANIT_LIBRARY_MEMORY_FIXTURE")) {
        const std::string text(raw);
        const nlohmann::json extra = text.size() > 4096
            ? nlohmann::json()
            : nlohmann::json::parse(text, nullptr, false);
        if (extra.is_array() && payload.contains("hits") && payload["hits"].is_array()) {
            std::size_t added = 0;
            for (const auto& hit : extra) {
                if (!hit.is_object() || added >= 4)
                    break;
                payload["hits"].push_back(hit);
                ++added;
            }
        }
    }
    return simple_ok(std::move(payload));
}

ToolDef make_library_search()
{
    return ToolDef{
        "library_search",
        "Search saved recordings, readings, and pictures or videos from a day. "
        "Recordings match the title and any saved transcript. Readings match the reader "
        "title, spoken.md, and the phone reader's source.md and page-N.md. "
        "Pictures and videos match the file name and the "
        "local day the file was saved. A recording with no transcript is still listed "
        "(has_text false). This tool does not transcribe. "
        "where=here is the device running this turn: the phone profile on the phone, "
        "the desktop profile on the desktop. where=peers dials each paired device "
        "whose library search grant is on. where=all is both. "
        "Pass roots for a camera or movies folder outside the profile. "
        "day is today, yesterday, or YYYY-MM-DD. from and to are inclusive.",
        nlohmann::json{
            {"type", "object"},
            {"properties", {
                {"query", {{"type", "string"},
                           {"description", "Words that must all appear in the title or saved text. Omit to list by kind and day."}}},
                {"kind", {{"type", "string"},
                          {"enum", {"any", "recording", "reading", "picture", "video"}},
                          {"description", "any (default), recording, reading, picture, or video."}}},
                {"where", {{"type", "string"},
                           {"enum", {"here", "peers", "all"}},
                           {"description", "here (default) is this device. peers is paired libraries this host can read. all is both."}}},
                {"device", {{"type", "string"},
                            {"description", "Only this device id or role (local, phone, desktop), from an earlier hit."}}},
                {"day", {{"type", "string"},
                         {"description", "today, yesterday, or YYYY-MM-DD. Local calendar day."}}},
                {"from", {{"type", "string"},
                          {"description", "Inclusive start day, YYYY-MM-DD."}}},
                {"to", {{"type", "string"},
                        {"description", "Inclusive end day, YYYY-MM-DD."}}},
                {"roots", {{"type", "array"},
                           {"items", {{"type", "string"}}},
                           {"description", "Extra folders on this host, such as a camera roll, searched with where=here."}}},
                {"limit", {{"type", "integer"},
                           {"minimum", 1},
                           {"maximum", 50},
                           {"description", "Max hits. Default 20."}}},
                {"include_untranscribed", {{"type", "boolean"},
                                           {"description", "List recordings and readings that have no saved text. Default true."}}},
                {"transcribe", {{"type", "boolean"},
                                {"description", "Reserved. true does not generate a transcript; the result says transcription was not run."}}},
            }},
        }};
}

} // namespace media::llm::path::detail
