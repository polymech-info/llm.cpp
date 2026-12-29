#pragma once

// GPT-Live (gpt-live-1.2) over WebRTC. The realtime WebSocket stays separate.
// Compiled into the desktop host when FEATURE_GPT_LIVE is on.

#include "llm/agent.hpp"
#include "llm/agent_launch.hpp"

#include <filesystem>
#include <functional>
#include <string>

namespace media::llm::gpt_live {

enum class TranscriptEvent {
    UserDelta,
    UserDone,
    AssistantDelta,
    AssistantDone,
};

using TranscriptSink = std::function<void(TranscriptEvent, const std::string&)>;
using AgentEventSink = std::function<void(const media::llm::agent::Event&)>;
using AgentStartedSink = std::function<void(const std::string& call_id, const std::string& goal)>;
using AgentDoneSink = std::function<void(const std::string& call_id, bool ok, const std::string& error)>;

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
    /// Chat session for delegated turns. Empty creates a Live-only session.
    std::string chat_session_id;
    /// Structured-memory session. Empty falls back to chat_session_id.
    std::string agent_session_id;
    /// Owner id for this call. Empty lets run() mint one.
    std::string call_id;
    /// Camera name, screen:N[:hwnd= / :wintitle=], or chrome:tab.
    /// Empty keeps video negotiated and closed.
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
    /// Host sink for spoken turns. Empty on the CLI, which prints to stdout.
    TranscriptSink on_transcript;
    /// Host sinks for a delegated Live brain run. Empty on the CLI.
    AgentStartedSink on_agent_started;
    AgentEventSink   on_agent_event;
    AgentDoneSink    on_agent_done;
};

/// `<config_dir>/gpt-live`. Status and command files live here.
std::filesystem::path runtime_dir();
std::filesystem::path status_path();
std::filesystem::path command_path();

/// Publish connecting status and a call id before the worker thread starts.
int begin_call(std::string& call_id, std::string& err);
void abandon_call(const std::string& call_id);
int run(const Request& request, std::string& err);
int request_video(const std::string& state, const std::string& input, std::string& err);
int request_mute(const std::string& state, std::string& err);
int request_stop(std::string& err);
/// Cancel the current delegated Live brain turn. The Live call stays up.
int request_cancel_brain();
int print_status(bool json, std::string& err);
/// JPEG bytes for the chrome:tab mailbox. Serve POST /v1/live/frame uses this.
int push_tab_frame(const std::uint8_t* jpeg, std::size_t size, std::string& err);
int push_tab_frame(const std::uint8_t* jpeg, std::size_t size, std::string& err,
                   const std::string& call_id, std::uint64_t generation, std::uint64_t seq);
/// Current tab-share generation. 0 when sharing is off.
std::uint64_t tab_share_generation();
std::string active_call_id();

} // namespace media::llm::gpt_live
