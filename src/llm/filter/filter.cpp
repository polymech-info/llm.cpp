#include "llm/filter/filter.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace media::llm::filter {

namespace {
thread_local FilterOptions t_active_filter;
thread_local bool t_filter_bound = false;
thread_local bool t_factory_finalizes = false;

constexpr int k_scan_depth_limit = 8;
constexpr std::size_t k_scan_byte_limit = 200000;
}

std::optional<FilterHit> match_untrusted_text(std::string_view lower, FilterChannel channel);

FilterAction stronger(FilterAction a, FilterAction b) noexcept
{
    return static_cast<int>(a) >= static_cast<int>(b) ? a : b;
}

const char* filter_action_token(FilterAction action) noexcept
{
    switch (action) {
        case FilterAction::Allow: return "allow";
        case FilterAction::Warn: return "warn";
        case FilterAction::Ask: return "ask";
        case FilterAction::RequireOwner: return "require_owner";
        case FilterAction::Deny: return "deny";
        case FilterAction::Abort: return "abort";
    }
    return "allow";
}

const char* filter_channel_token(FilterChannel channel) noexcept
{
    switch (channel) {
        case FilterChannel::Browser: return "browser";
        case FilterChannel::McpResult: return "mcp_result";
        case FilterChannel::McpDescription: return "mcp_description";
        case FilterChannel::FileRead: return "file_read";
        case FilterChannel::Download: return "download";
        case FilterChannel::SkillCatalog: return "skill_catalog";
        case FilterChannel::SkillBody: return "skill_body";
        case FilterChannel::AgentMd: return "agent_md";
        case FilterChannel::ToolArgs: return "tool_args";
        case FilterChannel::Command: return "command";
        case FilterChannel::AssistantMarkdown: return "assistant_markdown";
    }
    return "browser";
}

const char* filter_trust_token(FilterTrust trust) noexcept
{
    switch (trust) {
        case FilterTrust::Untrusted: return "untrusted";
        case FilterTrust::Mixed: return "mixed";
        case FilterTrust::Operator: return "operator";
    }
    return "untrusted";
}

bool json_flag(const nlohmann::json& node, const char* key, bool fallback)
{
    if (!node.is_object() || !node.contains(key) || !node[key].is_boolean())
        return fallback;
    return node[key].get<bool>();
}

std::string json_text(const nlohmann::json& node, const char* key, std::string fallback)
{
    if (!node.is_object() || !node.contains(key) || !node[key].is_string())
        return fallback;
    return node[key].get<std::string>();
}

bool channel_enabled(const FilterOptions& opt, FilterChannel channel)
{
    if (!opt.enabled)
        return false;
    switch (channel) {
        case FilterChannel::Browser: return opt.scan_browser;
        case FilterChannel::McpResult: return opt.scan_mcp_results;
        case FilterChannel::McpDescription: return opt.scan_mcp_descriptions;
        case FilterChannel::FileRead: return opt.scan_files;
        case FilterChannel::Download: return opt.scan_downloads;
        case FilterChannel::SkillCatalog:
        case FilterChannel::SkillBody: return opt.scan_skills;
        case FilterChannel::AgentMd: return opt.scan_agent_md;
        case FilterChannel::ToolArgs: return opt.scan_tool_args;
        case FilterChannel::Command: return opt.scan_commands;
        case FilterChannel::AssistantMarkdown: return opt.scan_assistant_markdown;
    }
    return true;
}

namespace {

FilterAction action_for(FilterChannel channel, FilterTrust trust)
{
    if (trust == FilterTrust::Operator || trust == FilterTrust::Mixed) {
        if (channel == FilterChannel::FileRead || channel == FilterChannel::SkillBody
            || channel == FilterChannel::AgentMd || channel == FilterChannel::SkillCatalog)
            return FilterAction::RequireOwner;
        return FilterAction::Warn;
    }
    return FilterAction::Deny;
}

struct ScanBudget {
    std::size_t bytes = 0;
    bool overflow = false;
    bool depth_hit = false;
};

FilterHit limit_hit(FilterChannel channel, FilterTrust trust, std::string_view why)
{
    FilterHit hit;
    hit.kind = "scan_limit";
    hit.reason = std::string(why);
    hit.channel = channel;
    hit.trust = trust;
    hit.action = action_for(channel, trust);
    if (hit.action == FilterAction::Warn)
        hit.action = FilterAction::Deny;
    return hit;
}

void consider_hit(std::optional<FilterHit>& best, FilterHit hit)
{
    if (!best || stronger(hit.action, best->action) == hit.action)
        best = std::move(hit);
}

void scan_one_string(std::string_view text,
                     FilterChannel channel,
                     FilterTrust trust,
                     const FilterOptions& opt,
                     ScanBudget& budget,
                     std::optional<FilterHit>& best)
{
    if (text.empty())
        return;
    if (budget.bytes >= k_scan_byte_limit) {
        budget.overflow = true;
        return;
    }
    std::string_view slice = text;
    if (budget.bytes + slice.size() > k_scan_byte_limit) {
        slice = slice.substr(0, k_scan_byte_limit - budget.bytes);
        budget.overflow = true;
    }
    budget.bytes += slice.size();
    if (auto hit = scan_text(slice, channel, trust, opt))
        consider_hit(best, std::move(*hit));
}

void scan_node(const nlohmann::json& node,
               FilterChannel channel,
               FilterTrust trust,
               const FilterOptions& opt,
               int depth,
               ScanBudget& budget,
               std::optional<FilterHit>& best)
{
    if (depth > k_scan_depth_limit) {
        budget.depth_hit = true;
        return;
    }
    if (node.is_string()) {
        scan_one_string(node.get_ref<const std::string&>(), channel, trust, opt, budget, best);
        return;
    }
    if (node.is_array()) {
        for (const auto& el : node)
            scan_node(el, channel, trust, opt, depth + 1, budget, best);
        return;
    }
    if (!node.is_object())
        return;
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.value().is_string() || it.value().is_object() || it.value().is_array())
            scan_node(it.value(), channel, trust, opt, depth + 1, budget, best);
    }
}

void redact_matching_string(nlohmann::json& slot,
                            FilterChannel channel,
                            const FilterOptions& opt)
{
    if (!slot.is_string())
        return;
    const std::string lower = normalize_text(slot.get_ref<const std::string&>(), opt.normalize);
    if (match_untrusted_text(lower, channel))
        slot = "[redacted: untrusted content removed]";
}

void redact_tree(nlohmann::json& node, int depth, FilterChannel channel, const FilterOptions& opt)
{
    if (depth > k_scan_depth_limit)
        return;
    if (node.is_string()) {
        redact_matching_string(node, channel, opt);
        return;
    }
    if (node.is_array()) {
        for (auto& el : node)
            redact_tree(el, depth + 1, channel, opt);
        return;
    }
    if (!node.is_object())
        return;
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.value().is_string() || it.value().is_object() || it.value().is_array())
            redact_tree(it.value(), depth + 1, channel, opt);
    }
}

void walk_provenance(FilterSessionState& session, const nlohmann::json& node, int depth)
{
    if (depth > 10)
        return;
    if (node.is_array()) {
        for (const auto& el : node)
            walk_provenance(session, el, depth + 1);
        return;
    }
    if (!node.is_object()) {
        if (node.is_string()) {
            const auto parsed = nlohmann::json::parse(node.get<std::string>(), nullptr, false);
            if (parsed.is_object() || parsed.is_array())
                walk_provenance(session, parsed, depth + 1);
        }
        return;
    }
    if (json_flag(node, "filter_quarantined")
        || json_flag(node, "prompt_injection_detected")
        || json_flag(node, "filter_detected")) {
        ContentProvenance p;
        p.quarantined = true;
        p.kind = json_text(node, "filter_kind",
                           json_text(node, "prompt_injection_kind", "detected"));
        p.action = FilterAction::Deny;
        session.items.push_back(std::move(p));
        session.untrusted_seen = true;
        session.quarantined = true;
    }
    if (node.contains("content"))
        walk_provenance(session, node["content"], depth + 1);
    if (node.contains("envelope"))
        walk_provenance(session, node["envelope"], depth + 1);
    if (node.contains("messages"))
        walk_provenance(session, node["messages"], depth + 1);
}

std::string lower_copy(std::string_view s)
{
    std::string o(s);
    for (char& c : o)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

void enable_all_channels(FilterOptions& opt)
{
    opt.scan_browser = true;
    opt.scan_mcp_results = true;
    opt.scan_mcp_descriptions = true;
    opt.scan_files = true;
    opt.scan_downloads = true;
    opt.scan_skills = true;
    opt.scan_agent_md = true;
    opt.scan_tool_args = true;
    opt.scan_commands = true;
    opt.scan_assistant_markdown = true;
}

} // namespace

std::optional<FilterHit> scan_text(std::string_view text,
                                   FilterChannel channel,
                                   FilterTrust trust,
                                   const FilterOptions& opt)
{
    if (!channel_enabled(opt, channel) || text.empty())
        return std::nullopt;
    const std::string lower = normalize_text(text, opt.normalize);
    auto hit = match_untrusted_text(lower, channel);
    if (!hit)
        return std::nullopt;
    hit->trust = trust;
    hit->action = action_for(channel, trust);
    return hit;
}

std::optional<FilterHit> scan_envelope(const nlohmann::json& envelope,
                                       FilterChannel channel,
                                       FilterTrust trust,
                                       const FilterOptions& opt)
{
    if (!channel_enabled(opt, channel))
        return std::nullopt;
    if (envelope_flags_quarantine(envelope) || envelope_flags_pending_owner(envelope)) {
        FilterHit hit;
        hit.kind = json_text(envelope, "filter_kind",
                             json_text(envelope, "prompt_injection_kind", "detected"));
        hit.reason = json_text(envelope, "filter_reason",
                               json_text(envelope, "prompt_injection_reason",
                                         "untrusted content previously flagged"));
        hit.channel = channel;
        hit.trust = trust;
        hit.action = action_for(channel, trust);
        return hit;
    }
    ScanBudget budget;
    std::optional<FilterHit> best;
    scan_node(envelope, channel, trust, opt, 0, budget, best);
    if (budget.overflow || budget.depth_hit) {
        consider_hit(best, limit_hit(channel, trust,
            budget.overflow
                ? "content exceeded the filter scan budget and was not fully examined"
                : "content exceeded the filter scan depth and was not fully examined"));
    }
    return best;
}

void apply_filter_guard(nlohmann::json& envelope, const FilterHit& hit)
{
    apply_filter_guard(envelope, hit, snapshot_filter_options());
}

void apply_filter_guard(nlohmann::json& envelope, const FilterHit& hit, const FilterOptions& opt)
{
    if (!envelope.is_object())
        envelope = nlohmann::json::object();
    redact_tree(envelope, 0, hit.channel, opt);
    envelope["ok"] = false;
    envelope["filter_detected"] = true;
    envelope["filter_quarantined"] = true;
    envelope["filter_pending_owner"] = false;
    envelope["filter_kind"] = hit.kind;
    envelope["filter_reason"] = hit.reason;
    envelope["filter_action"] = "quarantine";
    envelope["filter_channel"] = filter_channel_token(hit.channel);
    envelope["filter_trust"] = filter_trust_token(hit.trust);
    envelope["prompt_injection_detected"] = true;
    envelope["prompt_injection_kind"] = hit.kind;
    envelope["prompt_injection_reason"] = hit.reason;
    envelope["error"] =
        "Untrusted content in this document was withheld. The rest of the task "
        "continues. Execution requested by that content is blocked.";
}

void stamp_filter_pending_owner(nlohmann::json& envelope, const FilterHit& hit)
{
    if (!envelope.is_object())
        envelope = nlohmann::json::object();
    envelope["filter_detected"] = true;
    envelope["filter_pending_owner"] = true;
    envelope["filter_kind"] = hit.kind;
    envelope["filter_reason"] = hit.reason;
    envelope["filter_action"] = "require_owner";
    envelope["filter_channel"] = filter_channel_token(hit.channel);
    envelope["filter_trust"] = filter_trust_token(hit.trust);
}

bool envelope_flags_quarantine(const nlohmann::json& envelope)
{
    return envelope.is_object()
        && (json_flag(envelope, "filter_quarantined")
            || json_flag(envelope, "prompt_injection_detected"));
}

bool envelope_flags_pending_owner(const nlohmann::json& envelope)
{
    return envelope.is_object() && json_flag(envelope, "filter_pending_owner");
}

void observe_hit(FilterSessionState& session, const FilterHit& hit, std::string_view source_id)
{
    ContentProvenance p;
    p.channel = hit.channel;
    p.trust = hit.trust;
    p.action = hit.action;
    p.kind = hit.kind;
    p.source_id = std::string(source_id);
    p.quarantined = hit.action == FilterAction::Deny || hit.action == FilterAction::RequireOwner
        || hit.action == FilterAction::Abort;
    session.items.push_back(std::move(p));
    if (hit.trust == FilterTrust::Untrusted || hit.action == FilterAction::Deny)
        session.untrusted_seen = true;
    if (p.quarantined)
        session.quarantined = true;
}

void rebuild_session_from_json(FilterSessionState& session, const nlohmann::json& node)
{
    walk_provenance(session, node, 0);
}

FilterOptions parse_filter_options(bool enabled, std::string_view channels_csv)
{
    FilterOptions opt;
    opt.enabled = enabled;
    if (!enabled || channels_csv.empty())
        return opt;
    opt.scan_browser = false;
    opt.scan_mcp_results = false;
    opt.scan_mcp_descriptions = false;
    opt.scan_files = false;
    opt.scan_downloads = false;
    opt.scan_skills = false;
    opt.scan_agent_md = false;
    opt.scan_tool_args = false;
    opt.scan_commands = false;
    opt.scan_assistant_markdown = false;
    bool any_known = false;
    bool unknown = false;
    std::string cur;
    auto flush = [&] {
        const std::string tok = lower_copy(cur);
        cur.clear();
        if (tok.empty())
            return;
        if (tok == "browser") { opt.scan_browser = true; any_known = true; }
        else if (tok == "mcp" || tok == "mcp_results") {
            opt.scan_mcp_results = true;
            opt.scan_mcp_descriptions = true;
            any_known = true;
        } else if (tok == "mcp_descriptions") { opt.scan_mcp_descriptions = true; any_known = true; }
        else if (tok == "files") { opt.scan_files = true; any_known = true; }
        else if (tok == "downloads") { opt.scan_downloads = true; any_known = true; }
        else if (tok == "skills") { opt.scan_skills = true; any_known = true; }
        else if (tok == "agent_md") { opt.scan_agent_md = true; any_known = true; }
        else if (tok == "tool_args") { opt.scan_tool_args = true; any_known = true; }
        else if (tok == "commands") { opt.scan_commands = true; any_known = true; }
        else if (tok == "assistant_markdown") { opt.scan_assistant_markdown = true; any_known = true; }
        else unknown = true;
    };
    for (char c : channels_csv) {
        if (c == ',' || c == ' ') {
            if (!cur.empty())
                flush();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty())
        flush();
    if (unknown || !any_known)
        enable_all_channels(opt);
    return opt;
}

void replace_active_filter_options(FilterOptions opt)
{
    t_active_filter = std::move(opt);
    t_filter_bound = true;
}

void clear_active_filter_options()
{
    t_active_filter = FilterOptions{};
    t_filter_bound = false;
    t_factory_finalizes = false;
}

FilterOptions snapshot_filter_options()
{
    return t_filter_bound ? t_active_filter : FilterOptions{};
}

void set_factory_finalizes_results(bool enabled)
{
    t_factory_finalizes = enabled;
}

bool factory_finalizes_results()
{
    return t_factory_finalizes;
}

} // namespace media::llm::filter
