#pragma once

#include "llm/filter/filter.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace media::llm::filter {

struct ToolCallView {
    std::string name;
    nlohmann::json args = nlohmann::json::object();
    std::string cwd;
    std::string device;
};

struct FilterVerdict {
    FilterAction action = FilterAction::Allow;
    std::string reason;
    std::string kind;
    bool require_owner = false;
    bool abort_turn = false;
};

struct AuthorizeContext {
    FilterOptions options;
    FilterSessionState* session = nullptr;
    std::string consent_ui;
    bool yolo = false;
    bool ai_consent_review = false;
};

[[nodiscard]] FilterVerdict classify_tool_call(const ToolCallView& call,
                                               const FilterSessionState& session,
                                               const FilterOptions& opt);

[[nodiscard]] bool interactive_owner_available(std::string_view consent_ui, bool yolo);

[[nodiscard]] FilterVerdict authorize_tool_call(const ToolCallView& call,
                                                AuthorizeContext& ctx);

void observe_tool_result(FilterSessionState& session,
                         std::string_view tool_name,
                         const nlohmann::json& envelope,
                         std::string_view source_id,
                         const FilterOptions& opt);

struct FinalizedToolResult {
    nlohmann::json envelope;
    bool abort_turn = false;
    std::string abort_reason;
};

/// Scan, resolve owner consent, sanitize, and record provenance.
/// Callers publish only the returned envelope.
[[nodiscard]] FinalizedToolResult finalize_tool_result(
    std::string_view tool_name,
    nlohmann::json envelope,
    std::string_view source_id,
    AuthorizeContext& ctx);

class OwnerApprovalLease {
public:
    explicit OwnerApprovalLease(std::string command);
    ~OwnerApprovalLease();
    OwnerApprovalLease(const OwnerApprovalLease&) = delete;
    OwnerApprovalLease& operator=(const OwnerApprovalLease&) = delete;

private:
    std::string command_;
};

[[nodiscard]] bool owner_approval_held(std::string_view command);

} // namespace media::llm::filter
