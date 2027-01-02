#pragma once

#include "polymech_export.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace media::llm::filter {

enum class FilterChannel {
    Browser,
    McpResult,
    McpDescription,
    FileRead,
    Download,
    SkillCatalog,
    SkillBody,
    AgentMd,
    ToolArgs,
    Command,
    AssistantMarkdown
};

enum class FilterTrust { Untrusted, Mixed, Operator };

enum class FilterAction { Allow, Warn, Ask, RequireOwner, Deny, Abort };

[[nodiscard]] FilterAction stronger(FilterAction a, FilterAction b) noexcept;
[[nodiscard]] const char* filter_action_token(FilterAction action) noexcept;
[[nodiscard]] const char* filter_channel_token(FilterChannel channel) noexcept;
[[nodiscard]] const char* filter_trust_token(FilterTrust trust) noexcept;

struct FilterHit {
    std::string kind;
    std::string reason;
    FilterAction action = FilterAction::Allow;
    FilterChannel channel = FilterChannel::Browser;
    FilterTrust trust = FilterTrust::Untrusted;
};

struct FilterOptions {
    bool enabled = true;
    bool scan_browser = true;
    bool scan_mcp_results = true;
    bool scan_mcp_descriptions = true;
    bool scan_files = true;
    bool scan_downloads = true;
    bool scan_skills = true;
    bool scan_agent_md = true;
    bool scan_tool_args = true;
    bool scan_commands = true;
    bool scan_assistant_markdown = true;
    bool normalize = true;
};

struct ContentProvenance {
    FilterChannel channel = FilterChannel::Browser;
    FilterTrust trust = FilterTrust::Untrusted;
    FilterAction action = FilterAction::Allow;
    std::string kind;
    std::string source_id;
    bool quarantined = false;
};

struct FilterSessionState {
    bool untrusted_seen = false;
    bool quarantined = false;
    bool followthrough_denied = false;
    bool compromised = false;
    std::vector<ContentProvenance> items;
};

[[nodiscard]] POLYMECH_API std::string normalize_text(std::string_view text, bool enabled);

[[nodiscard]] POLYMECH_API std::optional<FilterHit> scan_text(
    std::string_view text,
    FilterChannel channel,
    FilterTrust trust,
    const FilterOptions& opt);

[[nodiscard]] POLYMECH_API std::optional<FilterHit> scan_envelope(
    const nlohmann::json& envelope,
    FilterChannel channel,
    FilterTrust trust,
    const FilterOptions& opt);

POLYMECH_API void apply_filter_guard(nlohmann::json& envelope, const FilterHit& hit);
POLYMECH_API void apply_filter_guard(nlohmann::json& envelope,
                                     const FilterHit& hit,
                                     const FilterOptions& opt);

POLYMECH_API void stamp_filter_pending_owner(nlohmann::json& envelope, const FilterHit& hit);

[[nodiscard]] POLYMECH_API bool envelope_flags_quarantine(const nlohmann::json& envelope);
[[nodiscard]] POLYMECH_API bool envelope_flags_pending_owner(const nlohmann::json& envelope);

[[nodiscard]] POLYMECH_API bool channel_enabled(const FilterOptions& opt, FilterChannel channel);

POLYMECH_API void observe_hit(FilterSessionState& session,
                              const FilterHit& hit,
                              std::string_view source_id);

POLYMECH_API void rebuild_session_from_json(FilterSessionState& session,
                                            const nlohmann::json& node);

[[nodiscard]] POLYMECH_API FilterOptions parse_filter_options(
    bool enabled,
    std::string_view channels_csv);

/// Bind this thread's filter options for the current turn. Parallel workers
/// must rebind before scanning. Snapshot reads the bound value, or defaults.
POLYMECH_API void replace_active_filter_options(FilterOptions opt);
POLYMECH_API void clear_active_filter_options();

[[nodiscard]] POLYMECH_API FilterOptions snapshot_filter_options();

POLYMECH_API void set_factory_finalizes_results(bool enabled);
[[nodiscard]] POLYMECH_API bool factory_finalizes_results();

[[nodiscard]] POLYMECH_API bool json_flag(const nlohmann::json& node,
                                          const char* key,
                                          bool fallback = false);
[[nodiscard]] POLYMECH_API std::string json_text(const nlohmann::json& node,
                                                 const char* key,
                                                 std::string fallback = {});

} // namespace media::llm::filter
