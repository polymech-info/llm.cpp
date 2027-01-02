#pragma once
//
// media::llm::run — command validation for the Run Tool.
//
// Verdicts:
//   Allow         — clean, runs without comment.
//   Warn          — pervasive shell idioms. Logged and allowed.
//   WarnStrict    — legacy alias; script execution now returns RequireOwner.
//   RequireOwner  — risky admin/dev command. Owner must approve once.
//   Deny          — non-overridable policy (empty, isolation, product rules).
//
// validate_command evaluates every validator and keeps the strongest verdict.
//

#include "polymech_export.h"

#include <string>

namespace media::llm::run {

enum class ValidationTier { Allow, Warn, WarnStrict, RequireOwner, Deny };

struct ValidationResult {
    ValidationTier tier = ValidationTier::Allow;
    std::string    reason;
};

/// Run the full validator chain against a command string.
/// Returns the strongest verdict across all validators.
POLYMECH_API ValidationResult validate_command(const std::string& command,
                                               const std::string& shell_hint);

} // namespace media::llm::run
