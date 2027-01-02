#include "llm/tools/browser_use/browser_use_inject.hpp"

#include "llm/filter/filter.hpp"

namespace media::llm::browser_use {

std::optional<PromptInjectionHit> detect_prompt_injection(std::string_view text)
{
    const auto opt = media::llm::filter::snapshot_filter_options();
    auto hit = media::llm::filter::scan_text(
        text, media::llm::filter::FilterChannel::Browser,
        media::llm::filter::FilterTrust::Untrusted, opt);
    if (!hit)
        return std::nullopt;
    return PromptInjectionHit{hit->kind, hit->reason};
}

std::optional<PromptInjectionHit> detect_prompt_injection_in_envelope(
    const nlohmann::json& envelope)
{
    const auto opt = media::llm::filter::snapshot_filter_options();
    auto hit = media::llm::filter::scan_envelope(
        envelope, media::llm::filter::FilterChannel::Browser,
        media::llm::filter::FilterTrust::Untrusted, opt);
    if (!hit)
        return std::nullopt;
    return PromptInjectionHit{hit->kind, hit->reason};
}

void apply_prompt_injection_guard(nlohmann::json& envelope, const PromptInjectionHit& hit)
{
    media::llm::filter::FilterHit fh;
    fh.kind = hit.kind;
    fh.reason = hit.reason;
    fh.action = media::llm::filter::FilterAction::Deny;
    fh.channel = media::llm::filter::FilterChannel::Browser;
    fh.trust = media::llm::filter::FilterTrust::Untrusted;
    media::llm::filter::apply_filter_guard(envelope, fh, media::llm::filter::snapshot_filter_options());
}

bool envelope_flags_prompt_injection(const nlohmann::json& envelope)
{
    return media::llm::filter::envelope_flags_quarantine(envelope);
}

std::optional<PromptInjectionHit> detect_injection_followthrough_command(
    std::string_view command)
{
    return detect_prompt_injection(command);
}

} // namespace media::llm::browser_use
