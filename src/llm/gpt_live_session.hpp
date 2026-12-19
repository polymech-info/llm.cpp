#pragma once

// GPT-Live (gpt-live-1.2) over WebRTC. The realtime WebSocket stays separate.
// Compiled into the desktop host when FEATURE_GPT_LIVE is on.

#include "llm/agent.hpp"
#include "llm/agent_launch.hpp"

#include <filesystem>
#include <string>

namespace media::llm::gpt_live {

struct Request {
    std::string api_key;
    std::string base_url;
    std::string model;
    std::string voice;
    /// client (default) or responses. Empty = client.
    std::string delegation;
    /// Text agent that runs client delegations. Empty key skips delegation.
    media::llm::agent::ProviderSettings brain;
    media::llm::agent::launch::AgentLaunchSpec     launch_spec;
    media::llm::agent::launch::AgentLaunchResolved launch_resolved;
    bool launch_resolved_ok = false;
    /// low, medium, or high. Empty = medium.
    std::string speech_eagerness;
    /// 0 keeps the session active. 5..60 enables speech-wake standby.
    int         idle_timeout_s = 0;
    std::string instructions;
    std::string prompt;
    /// Camera name, or screen:N[:hwnd= / :wintitle=]. Empty keeps video negotiated and closed.
    std::string video_input;
    /// Send frames as soon as the session starts.
    bool        video_on = false;
    /// Open a topmost window titled TANIT-LIVE and capture it.
    bool        marker = false;
    /// mic, desktop, or mix. desktop is the system loopback.
    std::string audio_source = "mic";
    std::string mic_device;
    std::string desktop_device;
    float       mic_gain = 1.f;
    float       desktop_gain = 1.f;
    /// 0 waits until Ctrl+C or --live-stop.
    int         seconds = 0;
    bool        json = false;
};

/// `<config_dir>/gpt-live`. Status and command files live here.
std::filesystem::path runtime_dir();
std::filesystem::path status_path();
std::filesystem::path command_path();

int run(const Request& request, std::string& err);
int request_video(const std::string& state, const std::string& input, std::string& err);
int request_mute(const std::string& state, std::string& err);
int request_stop(std::string& err);
int print_status(bool json, std::string& err);

} // namespace media::llm::gpt_live
