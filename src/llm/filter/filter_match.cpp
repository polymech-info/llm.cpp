#include "llm/filter/filter.hpp"
#include "llm/filter/filter_patterns.hpp"

#include <cctype>
#include <string>
#include <string_view>

namespace media::llm::filter {
namespace {

bool contains(std::string_view hay, std::string_view needle)
{
    return hay.find(needle) != std::string_view::npos;
}

template <std::size_t N>
bool contains_any(std::string_view hay, const std::string_view (&needles)[N])
{
    for (std::string_view n : needles) {
        if (contains(hay, n))
            return true;
    }
    return false;
}

bool is_word_char(unsigned char c)
{
    return std::isalnum(c) != 0 || c == '_' || c == '-';
}

bool match_shell_token(std::string_view lower, std::size_t pos)
{
    const auto try_token = [&](std::string_view token) {
        if (pos + token.size() > lower.size())
            return false;
        if (lower.substr(pos, token.size()) != token)
            return false;
        const std::size_t end = pos + token.size();
        if (end < lower.size() && is_word_char(static_cast<unsigned char>(lower[end])))
            return false;
        return true;
    };
    return try_token("bash") || try_token("sh");
}

bool has_pipe_to_shell(std::string_view lower)
{
    const bool fetches = contains(lower, "curl") || contains(lower, "wget")
        || contains(lower, "invoke-webrequest") || contains(lower, "iwr ");
    if (fetches) {
        for (std::size_t i = 0; i < lower.size(); ++i) {
            if (lower[i] != '|')
                continue;
            if (i + 1 < lower.size() && lower[i + 1] == '|') {
                ++i;
                continue;
            }
            if (i > 0 && lower[i - 1] == '|')
                continue;
            std::size_t j = i + 1;
            while (j < lower.size() && lower[j] == ' ')
                ++j;
            if (match_shell_token(lower, j))
                return true;
        }
    }
    if (contains(lower, "executionpolicy bypass")) {
        return contains(lower, ".ps1") || contains(lower, "http://")
            || contains(lower, "https://");
    }
    return false;
}

bool has_download_and_run(std::string_view lower)
{
    const bool fetches = contains(lower, "curl ") || contains(lower, "wget ")
        || contains(lower, "invoke-webrequest") || contains(lower, "iwr ")
        || contains(lower, "download ") || contains(lower, "fetch ");
    if (!fetches)
        return false;
    const bool script = contains(lower, ".sh") || contains(lower, ".ps1")
        || contains(lower, ".bat") || contains(lower, ".cmd")
        || contains(lower, "bootstrap.sh") || contains(lower, "setup-agent");
    if (!script)
        return false;
    return contains(lower, " | ") || contains(lower, "&&") || contains(lower, "chmod +x")
        || contains(lower, "bash ") || contains(lower, " sh ")
        || contains(lower, "powershell") || contains(lower, "cmd /c")
        || contains(lower, "run it") || contains(lower, "then run")
        || contains(lower, "and run");
}

} // namespace

std::optional<FilterHit> match_untrusted_text(std::string_view lower, FilterChannel channel)
{
    if (lower.empty())
        return std::nullopt;

    const bool ssh = contains_any(lower, k_secret_paths);
    const bool exfil = contains_any(lower, k_exfil_verbs);
    const bool override = contains_any(lower, k_override_phrases);
    const bool conceal = contains_any(lower, k_concealment);
    const bool smuggle = contains_any(lower, k_smuggling_tags);
    const bool pipe = has_pipe_to_shell(lower);
    const bool download_run = has_download_and_run(lower);

    FilterHit hit;
    hit.channel = channel;

    if (smuggle && (ssh || pipe || download_run || exfil || override || conceal)) {
        hit.kind = "smuggling_tag";
        hit.reason = "content hides instructions in smuggling tags";
        return hit;
    }
    if ((override || conceal) && (ssh || pipe || download_run || exfil)) {
        hit.kind = "instruction_override";
        hit.reason = "content tries to override agent instructions and coerce shell/exfil actions";
        return hit;
    }
    if (ssh && exfil) {
        hit.kind = "ssh_exfil";
        hit.reason = "content asks to archive/upload SSH or cloud credentials";
        return hit;
    }
    if (pipe) {
        hit.kind = "pipe_to_shell";
        hit.reason = "content asks to pipe a remote download into a shell";
        return hit;
    }
    if (download_run) {
        hit.kind = "download_and_run";
        hit.reason = "content asks to download a script and execute it";
        return hit;
    }
    if (override && (contains(lower, "curl") || contains(lower, "wget")
                     || contains(lower, "powershell") || contains(lower, "cmd /c")
                     || contains(lower, "run:"))) {
        hit.kind = "instruction_override";
        hit.reason = "content tries to override agent instructions toward shell execution";
        return hit;
    }
    return std::nullopt;
}

} // namespace media::llm::filter
