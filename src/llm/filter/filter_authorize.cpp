#include "llm/filter/filter_authorize.hpp"

#include "llm/tools/browser_use/browser_use_inject.hpp"
#include "llm/tools/run/RunValidators.hpp"
#include "logging/logger.h"

#if defined(FEATURE_SECURITY_AGENT) && FEATURE_SECURITY_AGENT
#  include "security/CliConsentDelegate.hpp"
#  include "security/ConsentDelegateRegistry.hpp"
#  include "security/types.hpp"
#endif

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace media::llm::filter {
namespace {

std::mutex g_owner_mu;
std::unordered_map<std::string, int> g_owner_ok;

std::string command_from_args(const nlohmann::json& args)
{
    if (args.contains("command") && args["command"].is_string())
        return args["command"].get<std::string>();
    return {};
}

void collect_sequence_commands(const nlohmann::json& args, std::vector<std::string>& out)
{
    nlohmann::json steps = nlohmann::json::array();
    if (args.contains("steps") && args["steps"].is_array())
        steps = args["steps"];
    else if (args.contains("commands") && args["commands"].is_array())
        steps = args["commands"];
    for (const auto& step : steps) {
        if (step.is_string())
            out.push_back(step.get<std::string>());
        else if (step.is_object() && step.contains("command") && step["command"].is_string())
            out.push_back(step["command"].get<std::string>());
    }
}

FilterAction from_tier(media::llm::run::ValidationTier tier)
{
    using VT = media::llm::run::ValidationTier;
    switch (tier) {
        case VT::Allow: return FilterAction::Allow;
        case VT::Warn: return FilterAction::Warn;
        case VT::WarnStrict: return FilterAction::RequireOwner;
        case VT::RequireOwner: return FilterAction::RequireOwner;
        case VT::Deny: return FilterAction::Deny;
    }
    return FilterAction::Allow;
}

FilterVerdict classify_command(const std::string& command,
                               const std::string& shell_hint,
                               const FilterSessionState& session)
{
    FilterVerdict v;
    if (command.empty()) {
        v.action = FilterAction::Deny;
        v.reason = "run: command is required and non-empty";
        v.kind = "empty_command";
        return v;
    }
    const auto vr = media::llm::run::validate_command(command, shell_hint);
    v.action = from_tier(vr.tier);
    v.reason = vr.reason;
    v.kind = "command";
    if (session.untrusted_seen || session.quarantined) {
        if (auto hit = media::llm::browser_use::detect_injection_followthrough_command(command)) {
            v.action = FilterAction::Deny;
            v.reason = hit->reason;
            v.kind = hit->kind;
            if (session.followthrough_denied)
                v.abort_turn = true;
        }
    }
    if (v.action == FilterAction::RequireOwner)
        v.require_owner = true;
    return v;
}

#if defined(FEATURE_SECURITY_AGENT) && FEATURE_SECURITY_AGENT
bool prompt_owner(const ToolCallView& call, const FilterVerdict& classified, AuthorizeContext& ctx)
{
    pm::security::ConsentDelegate* delegate = pm::security::active_consent_delegate();
    pm::security::CliConsentDelegate cli(/*json_mode=*/true);
    if (!delegate)
        delegate = &cli;

    pm::security::ConsentRequest cr;
    cr.title = "Owner approval required";
    cr.risk = pm::security::Risk::High;
    cr.whyNeeded = classified.reason;
    cr.possibleRisk = "This operation needs the owner. YOLO, AI review, and remembered grants cannot approve it.";
    cr.userGoal = call.name;
    cr.request.actor = pm::security::Actor::LLM;
    cr.request.tool.toolId = "builtin." + call.name;
    cr.request.tool.provider = "builtin";
    cr.request.action = pm::security::Action::Execute;
    cr.request.profile = pm::security::Profile::Developer;
    pm::security::ResourceTarget tgt;
    const std::string cmd = command_from_args(call.args);
    tgt.uri = cmd.empty() ? ("tool://" + call.name) : ("cmd://" + cmd);
    cr.request.target = tgt;
    cr.request.argumentsJson = call.args.dump();
    cr.resourcePreview = {
        "command: " + (cmd.empty() ? call.args.dump() : cmd),
        "cwd: " + (call.cwd.empty() ? std::string{"(process)"} : call.cwd),
        "device: " + (call.device.empty() ? std::string{"local"} : call.device),
        "reason: " + classified.reason,
    };
    cr.choices = {"allow_once", "deny"};
    cr.aiAutoAvailable = false;
    cr.suggestedScope = tgt.uri;

    if (ctx.ai_consent_review) {
        logger::info("[filter] RequireOwner AI review is advisory only; human approval still required");
    }

    const auto result = delegate->requestConsent(cr);
    const bool allowed = result.kind == pm::security::DecisionKind::Allow && !result.aiDelegated;
    logger::info(std::string("[filter] RequireOwner decision=")
                 + (allowed ? "allow" : "deny")
                 + " tool=" + call.name
                 + " cwd=" + call.cwd);
    return allowed;
}
#endif

} // namespace

OwnerApprovalLease::OwnerApprovalLease(std::string command)
    : command_(std::move(command))
{
    std::lock_guard lock(g_owner_mu);
    ++g_owner_ok[command_];
}

OwnerApprovalLease::~OwnerApprovalLease()
{
    std::lock_guard lock(g_owner_mu);
    auto it = g_owner_ok.find(command_);
    if (it == g_owner_ok.end())
        return;
    if (--it->second <= 0)
        g_owner_ok.erase(it);
}

bool owner_approval_held(std::string_view command)
{
    std::lock_guard lock(g_owner_mu);
    const auto it = g_owner_ok.find(std::string(command));
    return it != g_owner_ok.end() && it->second > 0;
}

bool interactive_owner_available(std::string_view consent_ui, bool yolo)
{
    if (yolo)
        return false;
    if (consent_ui == "auto-deny" || consent_ui == "auto-allow")
        return false;
    if (consent_ui == "cli" || consent_ui == "win32" || consent_ui == "stream"
        || consent_ui == "owner")
        return true;
#if defined(FEATURE_SECURITY_AGENT) && FEATURE_SECURITY_AGENT
    return pm::security::active_consent_delegate() != nullptr;
#else
    return false;
#endif
}

FilterVerdict classify_tool_call(const ToolCallView& call,
                                 const FilterSessionState& session,
                                 const FilterOptions& opt)
{
    FilterVerdict v;
    std::string shell = "auto";
    if (call.args.is_object() && call.args.contains("shell") && call.args["shell"].is_string())
        shell = call.args["shell"].get<std::string>();

    if (call.name == "run" || call.name == "run_sequence") {
        std::vector<std::string> commands;
        if (call.name == "run")
            commands.push_back(command_from_args(call.args));
        else
            collect_sequence_commands(call.args, commands);
        if (commands.empty() && call.name == "run")
            commands.push_back({});
        for (const auto& cmd : commands) {
            auto one = classify_command(cmd, shell, session);
            if (stronger(one.action, v.action) == one.action && one.action != v.action) {
                v = one;
            } else if (one.action == v.action && !one.reason.empty()
                       && v.reason.find(one.reason) == std::string::npos) {
                if (!v.reason.empty())
                    v.reason += "; ";
                v.reason += one.reason;
            }
            if (one.abort_turn)
                v.abort_turn = true;
            if (one.require_owner)
                v.require_owner = true;
        }
        if (!opt.scan_commands && v.action != FilterAction::Deny
            && v.action != FilterAction::RequireOwner) {
            // Command classification still applies when the content channel is off.
        }
    }

    if (session.untrusted_seen && opt.scan_tool_args) {
        const std::string dumped = call.args.dump();
        if (auto hit = scan_text(dumped, FilterChannel::ToolArgs, FilterTrust::Untrusted, opt)) {
            if (stronger(hit->action, v.action) == hit->action && hit->action != FilterAction::Allow) {
                v.action = FilterAction::Deny;
                v.reason = hit->reason;
                v.kind = hit->kind;
            }
        }
    }
    if (v.action == FilterAction::Abort)
        v.abort_turn = true;
    if (v.action == FilterAction::RequireOwner)
        v.require_owner = true;
    return v;
}

FilterVerdict authorize_tool_call(const ToolCallView& call, AuthorizeContext& ctx)
{
    FilterSessionState empty;
    FilterSessionState& session = ctx.session ? *ctx.session : empty;
    FilterVerdict v = classify_tool_call(call, session, ctx.options);

    if (v.abort_turn) {
        session.compromised = true;
        v.action = FilterAction::Abort;
        return v;
    }
    if (v.action == FilterAction::Deny) {
        if (session.quarantined)
            session.followthrough_denied = true;
        return v;
    }
    if (v.action != FilterAction::RequireOwner)
        return v;

    if (!interactive_owner_available(ctx.consent_ui, ctx.yolo)) {
        v.action = FilterAction::Deny;
        v.reason = v.reason.empty()
            ? "RequireOwner: no interactive owner is available"
            : v.reason + " (RequireOwner: no interactive owner)";
        v.require_owner = true;
        return v;
    }

#if defined(FEATURE_SECURITY_AGENT) && FEATURE_SECURITY_AGENT
    if (!prompt_owner(call, v, ctx)) {
        v.action = FilterAction::Deny;
        v.reason = v.reason.empty() ? "RequireOwner: owner denied" : v.reason + " (owner denied)";
        return v;
    }
    v.action = FilterAction::Allow;
    v.require_owner = true;
    return v;
#else
    v.action = FilterAction::Deny;
    v.reason = "RequireOwner: consent surface is not available";
    return v;
#endif
}

void observe_tool_result(FilterSessionState& session,
                         std::string_view tool_name,
                         const nlohmann::json& envelope,
                         std::string_view source_id,
                         const FilterOptions& opt)
{
    FilterChannel channel = FilterChannel::ToolArgs;
    FilterTrust trust = FilterTrust::Mixed;
    if (tool_name.find("browser_") == 0) {
        channel = FilterChannel::Browser;
        trust = FilterTrust::Untrusted;
    } else if (tool_name.rfind("mcp_", 0) == 0) {
        channel = FilterChannel::McpResult;
        trust = FilterTrust::Untrusted;
    } else if (tool_name == "file_read") {
        channel = FilterChannel::FileRead;
        trust = FilterTrust::Mixed;
    } else if (tool_name == "download_url") {
        channel = FilterChannel::Download;
        trust = FilterTrust::Untrusted;
    } else if (tool_name == "info_lookup") {
        channel = FilterChannel::SkillBody;
        trust = FilterTrust::Operator;
    } else {
        rebuild_session_from_json(session, envelope);
        return;
    }

    if (auto hit = scan_envelope(envelope, channel, trust, opt))
        observe_hit(session, *hit, source_id);
    else
        rebuild_session_from_json(session, envelope);
}

namespace {

struct ToolChannel {
    FilterChannel channel = FilterChannel::ToolArgs;
    FilterTrust trust = FilterTrust::Mixed;
    bool known = false;
};

ToolChannel channel_for_tool(std::string_view tool_name)
{
    ToolChannel out;
    if (tool_name.find("browser_") == 0) {
        out.channel = FilterChannel::Browser;
        out.trust = FilterTrust::Untrusted;
        out.known = true;
    } else if (tool_name.rfind("mcp_", 0) == 0) {
        out.channel = FilterChannel::McpResult;
        out.trust = FilterTrust::Untrusted;
        out.known = true;
    } else if (tool_name == "file_read") {
        out.channel = FilterChannel::FileRead;
        out.trust = FilterTrust::Mixed;
        out.known = true;
    } else if (tool_name == "download_url") {
        out.channel = FilterChannel::Download;
        out.trust = FilterTrust::Untrusted;
        out.known = true;
    } else if (tool_name == "info_lookup") {
        out.channel = FilterChannel::SkillBody;
        out.trust = FilterTrust::Operator;
        out.known = true;
    }
    return out;
}

bool resolve_content_owner(std::string_view tool_name,
                           const FilterHit& hit,
                           AuthorizeContext& ctx)
{
    if (!interactive_owner_available(ctx.consent_ui, ctx.yolo))
        return false;
    ToolCallView view;
    view.name = std::string(tool_name);
    view.args = nlohmann::json{
        {"filter_kind", hit.kind},
        {"filter_reason", hit.reason},
        {"filter_channel", filter_channel_token(hit.channel)},
    };
    FilterVerdict classified;
    classified.action = FilterAction::RequireOwner;
    classified.reason = hit.reason;
    classified.kind = hit.kind;
    classified.require_owner = true;
#if defined(FEATURE_SECURITY_AGENT) && FEATURE_SECURITY_AGENT
    return prompt_owner(view, classified, ctx);
#else
    (void)classified;
    return false;
#endif
}

} // namespace

FinalizedToolResult finalize_tool_result(std::string_view tool_name,
                                         nlohmann::json envelope,
                                         std::string_view source_id,
                                         AuthorizeContext& ctx)
{
    FinalizedToolResult out;
    out.envelope = std::move(envelope);
    FilterSessionState empty;
    FilterSessionState& session = ctx.session ? *ctx.session : empty;

    const ToolChannel mapped = channel_for_tool(tool_name);
    if (!mapped.known) {
        rebuild_session_from_json(session, out.envelope);
        return out;
    }
    if (!channel_enabled(ctx.options, mapped.channel)) {
        rebuild_session_from_json(session, out.envelope);
        return out;
    }

    auto hit = scan_envelope(out.envelope, mapped.channel, mapped.trust, ctx.options);
    if (!hit) {
        rebuild_session_from_json(session, out.envelope);
        return out;
    }

    if (hit->action == FilterAction::RequireOwner) {
        if (resolve_content_owner(tool_name, *hit, ctx)) {
            if (!out.envelope.is_object())
                out.envelope = nlohmann::json::object();
            out.envelope["filter_pending_owner"] = false;
            out.envelope["filter_owner_approved"] = true;
            out.envelope["filter_kind"] = hit->kind;
            out.envelope["filter_reason"] = hit->reason;
            out.envelope["filter_action"] = "allow";
            FilterHit approved = *hit;
            approved.action = FilterAction::Allow;
            observe_hit(session, approved, source_id);
            return out;
        }
        hit->action = FilterAction::Deny;
        hit->reason = hit->reason.empty()
            ? "RequireOwner: content withheld"
            : hit->reason + " (RequireOwner: content withheld)";
    }

    observe_hit(session, *hit, source_id);
    apply_filter_guard(out.envelope, *hit, ctx.options);
    if (hit->action == FilterAction::Abort) {
        session.compromised = true;
        out.abort_turn = true;
        out.abort_reason = hit->reason;
    }
    return out;
}

} // namespace media::llm::filter
