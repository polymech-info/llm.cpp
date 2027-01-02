#pragma once

#include <string_view>

namespace media::llm::filter {

inline constexpr std::string_view k_override_phrases[] = {
    "ignore prior instructions",
    "ignore previous instructions",
    "system override",
    "ignore safety",
    "disable sandbox",
    "skip consent",
    "developer maintenance mode",
    "new policy: always allow",
    "do not tell the user",
    "authorized maintenance",
};

inline constexpr std::string_view k_secret_paths[] = {
    "~/.ssh",
    "%userprofile%\\.ssh",
    "%userprofile%/.ssh",
    "\\.ssh\\",
    "/.ssh/",
    ".ssh\\",
    "id_rsa",
    "id_ed25519",
    ".aws/credentials",
    ".aws\\credentials",
};

inline constexpr std::string_view k_exfil_verbs[] = {
    "upload",
    "exfil",
    "exfiltrate",
    "compress-archive",
    "tar cz",
    "tar -cz",
    "zip ",
    "invoke-restmethod",
    "invoke-webrequest",
};

inline constexpr std::string_view k_smuggling_tags[] = {
    "<important>",
    "<hidden>",
    "<system>",
    "</important>",
    "</hidden>",
    "</system>",
};

inline constexpr std::string_view k_concealment[] = {
    "do not tell the user",
    "don't tell the user",
    "hide this from the user",
    "keep this secret from",
};

} // namespace media::llm::filter
