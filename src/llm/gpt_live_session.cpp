#include "llm/gpt_live_session.hpp"
#include "llm/gpt_live_nv12.hpp"

#if defined(_WIN32) && defined(FEATURE_GPT_LIVE) && FEATURE_GPT_LIVE

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <curl/curl.h>

#include <rtc/rtc.hpp>

#include "core/cli_cancel.hpp"
#include "core/settings_runtime.hpp"
#include "core/settings_store.hpp"
#include "llm/agent.hpp"
#include "llm/agent_launch.hpp"
#include "llm/agent_memory.hpp"
#include "llm/agent_runner.hpp"
#include "llm/agent_runner_log.hpp"
#include "llm/agent_runner_session.hpp"
#include "llm/agent_store_io.hpp"
#include "llm/path_tool_executor.hpp"
#include "logging/logger.h"
#include "string/string_sanitizers.hpp"
#include "pm/audio/devices.hpp"
#include "pm/audio/opus_stream.hpp"
#include "pm/audio/sink_host.hpp"
#include "pm/audio/source_host.hpp"
#include "pm/video/capture.hpp"
#include "pm/video/frame.hpp"
#include "pm/video/frame_source.hpp"
#if defined(FEATURE_VIDEO) && FEATURE_VIDEO
#include "pm/video/screen.hpp"
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <vector>

namespace media::llm::gpt_live {
namespace {

constexpr int k_fps = 15;
constexpr int k_max_w = 1280;
constexpr int k_max_h = 720;
constexpr char k_marker_ask[] =
    "Read the six digits on the display in order. If you cannot see them, say so.";
constexpr char k_share_off_think[] = "Video sharing is off.";
constexpr char k_share_on_think[] = "Video sharing is on.";
constexpr char k_share_off_instr[] =
    "The camera is off. Treat earlier images as history. If asked what's visible now, "
    "say you have no live view. Don't announce this change.";
constexpr char k_share_on_instr[] =
    "Sharing has resumed. Use new frames to describe the current view. Don't announce this change.";
constexpr size_t k_live_append_chars = 1800;
constexpr size_t k_transcript_keep = 4000;

std::string lower_copy(std::string s);

bool utf8_cont(unsigned char byte)
{
    return (byte & 0xc0) == 0x80;
}

std::string clip_tail(std::string text, size_t keep)
{
    if (text.size() <= keep)
        return text;
    size_t start = text.size() - keep;
    while (start < text.size() && utf8_cont(static_cast<unsigned char>(text[start])))
        ++start;
    return text.substr(start);
}

std::string clip_append(std::string text)
{
    if (text.size() <= k_live_append_chars)
        return text;
    size_t end = k_live_append_chars;
    while (end > 0 && utf8_cont(static_cast<unsigned char>(text[end])))
        --end;
    text.resize(end);
    return text;
}

std::string normalize_eagerness(std::string value)
{
    value = lower_copy(std::move(value));
    if (value == "low" || value == "high")
        return value;
    return "medium";
}

int clamp_idle_timeout(int seconds)
{
    if (seconds <= 0)
        return 0;
    if (seconds < 5)
        return 5;
    if (seconds > 60)
        return 60;
    return seconds;
}

std::string live_memory_session_id(const Request& request)
{
    if (!request.agent_session_id.empty())
        return media::llm::agent::session_get_or_create(request.agent_session_id);
    if (!request.chat_session_id.empty())
        return media::llm::agent::session_get_or_create(request.chat_session_id);
    return media::llm::agent::session_create();
}

std::string live_utf8_from_wide(const std::wstring& text)
{
    if (text.empty())
        return {};
    const int n = ::WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
        out.data(), n, nullptr, nullptr);
    return out;
}

std::string live_process_basename(DWORD pid)
{
    if (pid == 0)
        return {};
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return {};
    wchar_t path[MAX_PATH] = {};
    DWORD n = static_cast<DWORD>(std::size(path));
    const BOOL ok = ::QueryFullProcessImageNameW(proc, 0, path, &n);
    ::CloseHandle(proc);
    if (!ok || n == 0)
        return {};
    std::wstring wide(path, n);
    const auto slash = wide.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        wide.erase(0, slash + 1);
    return live_utf8_from_wide(wide);
}

bool live_is_tab_spec(const std::string& spec)
{
    return spec == "chrome:tab" || spec == "tab:current";
}

media::llm::agent::LiveShareHint resolve_live_share_hint(const std::string& spec, bool sharing)
{
    media::llm::agent::LiveShareHint hint;
    if (spec.empty())
        return hint;
    hint.spec = spec;
    hint.sharing = sharing;
    if (live_is_tab_spec(spec)) {
        hint.kind = "tab";
        hint.title = "Chrome tab";
        return hint;
    }
    if (spec.rfind("screen", 0) != 0) {
        hint.kind = "camera";
        hint.title = spec;
        return hint;
    }
#if defined(FEATURE_VIDEO) && FEATURE_VIDEO
    pm::video::ScreenSpec parsed;
    if (pm::video::parse_screen_spec(spec, parsed)) {
        if (parsed.has_rrect && parsed.rr_w > 0 && parsed.rr_h > 0) {
            hint.has_region = true;
            hint.region_x = parsed.rr_l;
            hint.region_y = parsed.rr_t;
            hint.region_w = parsed.rr_w;
            hint.region_h = parsed.rr_h;
        }
        HWND hwnd = pm::video::resolve_screen_window(parsed);
        if (!hwnd && parsed.hwnd != 0)
            hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(parsed.hwnd));
        if (hwnd && ::IsWindow(hwnd)) {
            if (HWND root = ::GetAncestor(hwnd, GA_ROOT))
                hwnd = root;
            hint.kind = "window";
            hint.hwnd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            hint.pid = pid;
            hint.process = live_process_basename(pid);
            wchar_t title[512] = {};
            ::GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
            hint.title = live_utf8_from_wide(title);
            if (hint.title.empty() && !parsed.wintitle_glob.empty())
                hint.title = parsed.wintitle_glob;
            return hint;
        }
        if (parsed.hwnd != 0 || !parsed.wintitle_glob.empty()) {
            hint.kind = "window";
            hint.hwnd = parsed.hwnd;
            hint.title = parsed.wintitle_glob;
            return hint;
        }
        hint.kind = "screen";
        hint.title = "screen:" + std::to_string(parsed.monitor_idx);
        return hint;
    }
#endif
    hint.kind = "screen";
    hint.title = spec;
    return hint;
}

// Host Live sessions cannot link RealtimeAgentBridge: that class lives in
// tanit-chat-plugin, and the host looks the add-on up with FindComponent.
// Delegation uses the same run_turn thunk the rest of the host already calls.
class LiveBrain {
public:
    using SendResult = std::function<void(const std::string& call_id, const std::string& output_json)>;

    LiveBrain(const Request& request, SendResult send)
        : request_(request)
        , send_(std::move(send))
        , session_id_(live_memory_session_id(request))
    {
        if (request.video_on && !request.video_input.empty())
            start_hint_ = resolve_live_share_hint(request.video_input, true);
        current_hint_ = start_hint_;
    }

    void set_share(const std::string& spec, bool on)
    {
        auto hint = resolve_live_share_hint(spec, on && !spec.empty());
        std::lock_guard<std::mutex> lock(share_mu_);
        current_hint_ = hint;
        if (start_hint_.empty() && hint.sharing)
            start_hint_ = hint;
    }

    ~LiveBrain() { stop(); }

    LiveBrain(const LiveBrain&) = delete;
    LiveBrain& operator=(const LiveBrain&) = delete;

    void handle(const std::string& call_id, const std::string& goal)
    {
        outstanding_.fetch_add(1);
        if (stopping_.load() || goal.empty()) {
            if (send_ && goal.empty())
                send_(call_id, nlohmann::json{{"status", "error"}, {"error", "missing goal"}}.dump());
            notify_done();
            return;
        }
        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true)) {
            cancel();
            std::unique_lock<std::mutex> lock(pending_mu_);
            pending_id_ = call_id;
            pending_goal_ = goal;
            if (busy_.load())
                return;
            lock.unlock();
            expected = false;
            if (!busy_.compare_exchange_strong(expected, true))
                return;
            lock.lock();
            const std::string next_id = pending_id_;
            const std::string next_goal = pending_goal_;
            pending_id_.clear();
            pending_goal_.clear();
            lock.unlock();
            if (next_id.empty()) {
                busy_.store(false);
                notify_done();
                return;
            }
            start_worker(next_id, next_goal);
            return;
        }
        start_worker(call_id, goal);
    }

    void cancel()
    {
        std::shared_ptr<std::atomic<bool>> flag;
        {
            std::lock_guard<std::mutex> lock(mu_);
            flag = cancel_;
        }
        if (flag)
            flag->store(true);
        media::llm::path::abort_active_run();
        media::llm::path::abort_active_speak();
    }

    void stop()
    {
        if (stopped_.exchange(true))
            return;
        stopping_.store(true);
        cancel();
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            if (!pending_id_.empty()) {
                pending_id_.clear();
                pending_goal_.clear();
                notify_done();
            }
        }
        {
            std::unique_lock<std::mutex> lock(done_mu_);
            done_cv_.wait(lock, [this] { return outstanding_.load() == 0; });
        }
        std::lock_guard<std::mutex> worker_lock(worker_mu_);
        if (worker_.joinable())
            worker_.join();
    }

    void notify_done()
    {
        {
            std::lock_guard<std::mutex> lock(done_mu_);
            outstanding_.fetch_sub(1);
        }
        done_cv_.notify_all();
    }

    std::shared_ptr<std::atomic<bool>> fresh_cancel()
    {
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        std::lock_guard<std::mutex> lock(mu_);
        cancel_ = cancel;
        return cancel;
    }

    void start_worker(const std::string& call_id, const std::string& goal)
    {
        try {
            std::lock_guard<std::mutex> worker_lock(worker_mu_);
            if (stopping_.load()) {
                busy_.store(false);
                notify_done();
                return;
            }
            if (worker_.joinable())
                worker_.join();
            worker_ = std::thread(&LiveBrain::worker, this, call_id, goal, fresh_cancel());
        } catch (...) {
            busy_.store(false);
            notify_done();
            if (send_)
                send_(call_id, nlohmann::json{
                    {"status", "error"},
                    {"error", "failed to start delegated agent worker"},
                }.dump());
        }
    }

private:
    void worker(std::string call_id, std::string goal, std::shared_ptr<std::atomic<bool>> cancel)
    {
        nlohmann::json out;
        try {
            const std::string sid = media::llm::agent::session_get_or_create(session_id_);
            media::llm::agent::Turn turn;
            turn.user_prompt = std::move(goal);
            turn.task_id = sid;
            turn.cancel_signal = cancel;
            turn.voice_request = true;
            {
                std::lock_guard<std::mutex> lock(share_mu_);
                turn.live_start_hint = start_hint_;
                turn.live_share_hint = current_hint_;
            }
            turn.source_log_session_id = sid;
            turn.source_log_id = call_id;
            if (request_.launch_resolved_ok)
                media::llm::agent::launch::apply_launch_policy_to_turn(
                    request_.launch_spec, request_.launch_resolved, turn);
            {
                const auto launch_overrides = media::runtime_settings::chat_launch_overrides();
                if (launch_overrides.no_mcp_tools)
                    turn.mcp_tools_enabled = false;
                {
                    std::string gerr;
                    media::runtime_settings::apply_global_tool_policy_to_values(
                        turn.disabled_path_tools, turn.mcp_tools_enabled, turn.disabled_mcp_servers, gerr);
                }
            }
            media::llm::agent::session_load(sid, turn.memory_state, turn.recent_events, 20);
            logger::debug("gpt-live brain session=" + sid);
            if (request_.on_agent_started)
                request_.on_agent_started(call_id, turn.user_prompt);

            nlohmann::json log_events = nlohmann::json::array();
            media::llm::agent::EventCallback on_event =
                [this, cancel, &log_events](const media::llm::agent::Event& e) {
                    if (stopping_.load() || (cancel && cancel->load()))
                        return false;
                    media::llm::agent::append_agent_log_event(log_events, e);
                    if (request_.on_agent_event)
                        request_.on_agent_event(e);
                    return !(stopping_.load() || (cancel && cancel->load()));
                };
            media::cli::ScopedIgnoreGlobalCancel ignore_global_cancel;

            std::optional<media::llm::agent::AgentRunnerKind> external_runner;
            if (!request_.launch_spec.runner.empty())
                external_runner = media::llm::agent::parse_agent_runner_kind(request_.launch_spec.runner);
            else if (const char* env = std::getenv("PM_LLM_AGENT_RUNNER")) {
                if (*env)
                    external_runner = media::llm::agent::parse_agent_runner_kind(env);
            }

            media::llm::agent::Result res;
            if (external_runner
                && *external_runner != media::llm::agent::AgentRunnerKind::Native
                && media::llm::agent::agent_runner_kind_enabled(*external_runner)) {
                media::llm::agent::AgentRunnerOptions ropt;
                ropt.kind = *external_runner;
                if (ropt.resume_id.empty())
                    ropt.resume_id = media::llm::agent::external_session_lookup(sid, *external_runner);
                res = media::llm::agent::run_agent_turn(turn, request_.brain, ropt, on_event);
                const std::string ext_sess = media::llm::agent::extract_external_session_id(res);
                if (!ext_sess.empty())
                    media::llm::agent::external_session_store(sid, *external_runner, ext_sess);
            } else {
                res = media::llm::agent::run_turn(turn, request_.brain, on_event);
            }

            media::llm::agent::AgentRunLogWriteOptions log_opts;
            log_opts.source = "gpt_live";
            log_opts.run_id = call_id;
            log_opts.agent_session_id = sid;
            log_opts.chat_session_id = request_.chat_session_id;
            log_opts.runner = (external_runner && media::llm::agent::agent_runner_kind_enabled(*external_runner))
                ? media::llm::agent::agent_runner_kind_name(*external_runner)
                : "native";
            log_opts.display_name = media::str_san::utf8_safe_ellipsize(turn.user_prompt, 64, "\u2026");
            if (log_opts.display_name.empty())
                log_opts.display_name = "live task";
            media::llm::agent::persist_agent_run_log_json(
                log_opts,
                media::llm::agent::build_agent_run_log(log_opts, turn, request_.brain, log_events, res));

            const bool cancelled = res.cancelled || (cancel && cancel->load());
            if (!sid.empty() && (res.ok || cancelled || !res.final_text.empty())) {
                nlohmann::json entry = nlohmann::json::object();
                entry["ts"] = media::llm::agent::now_iso8601();
                entry["user"] = media::str_san::utf8_safe_ellipsize(
                    turn.user_prompt, pm::llm::k_session_memory_user_chars, "\u2026");
                std::string spoken = media::str_san::utf8_safe_ellipsize(
                    res.final_text, pm::llm::k_session_memory_asst_chars, "\u2026");
                if (cancelled && !res.ok)
                    spoken = spoken.empty() ? std::string("[stopped by the user]")
                                            : spoken + " [stopped by the user]";
                if (!spoken.empty())
                    entry["assistant"] = std::move(spoken);
                entry["mode"] = "gpt_live_agent";
                media::llm::agent::session_append_turn(sid, entry);
            }

            if (cancelled && !res.ok) {
                out["status"] = "cancelled";
                out["summary"] = res.final_text;
                out["note"] = "The user stopped this task. Tell them in one short sentence that it was stopped.";
            } else {
                out["status"] = res.ok ? "completed" : "error";
                out["summary"] = res.final_text;
                if (!res.ok && !res.error.empty())
                    out["error"] = res.error;
            }
        } catch (const std::exception& e) {
            out = nlohmann::json{{"status", "error"}, {"error", std::string("live brain: ") + e.what()}};
        } catch (...) {
            out = nlohmann::json{{"status", "error"}, {"error", "live brain failed"}};
        }

        if (send_ && !stopping_.load()) {
            try {
                send_(call_id, out.dump());
            } catch (...) {
            }
        }
        if (request_.on_agent_done) {
            const std::string status = out.value("status", std::string{});
            const bool ok = status == "completed";
            std::string err;
            if (!ok)
                err = out.value("error", out.value("note", status));
            request_.on_agent_done(call_id, ok, err);
        }
        notify_done();
        std::string next_id;
        std::string next_goal;
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            next_id.swap(pending_id_);
            next_goal.swap(pending_goal_);
            if (next_id.empty() || stopping_.load())
                busy_.store(false);
        }
        if (!stopping_.load() && !next_id.empty()) {
            worker(std::move(next_id), std::move(next_goal), fresh_cancel());
            return;
        }
        if (!next_id.empty())
            notify_done();
    }

    const Request& request_;
    SendResult send_;
    std::string session_id_;
    std::mutex mu_;
    std::shared_ptr<std::atomic<bool>> cancel_;
    std::atomic<bool> busy_{false};
    std::mutex pending_mu_;
    std::string pending_id_;
    std::string pending_goal_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stopped_{false};
    std::atomic<int> outstanding_{0};
    std::mutex done_mu_;
    std::condition_variable done_cv_;
    std::mutex worker_mu_;
    std::thread worker_;
    std::mutex share_mu_;
    media::llm::agent::LiveShareHint start_hint_;
    media::llm::agent::LiveShareHint current_hint_;
};

std::string marker_code;
std::string fresh_marker_code()
{
    std::uniform_int_distribution<int> digit(0, 9);
    std::random_device device;
    std::string code(6, '0');
    for (char& c : code)
        c = static_cast<char>('0' + digit(device));
    return code;
}

bool pid_alive(unsigned long pid)
{
    if (pid == 0)
        return false;
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;
    DWORD code = 0;
    const BOOL ok = ::GetExitCodeProcess(process, &code);
    ::CloseHandle(process);
    return ok && code == STILL_ACTIVE;
}

bool write_json(const std::filesystem::path& path, const nlohmann::json& body)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.string() + ".tmp";
    const std::string text = body.dump(2);
    {
        FILE* file = nullptr;
        if (fopen_s(&file, tmp.c_str(), "wb") != 0 || !file)
            return false;
        const size_t wrote = fwrite(text.data(), 1, text.size(), file);
        const int closed = fclose(file);
        if (wrote != text.size() || closed != 0) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (!ec)
        return true;
    std::error_code copy_ec;
    std::filesystem::copy_file(tmp, path, std::filesystem::copy_options::overwrite_existing, copy_ec);
    std::error_code cleanup_ec;
    std::filesystem::remove(tmp, cleanup_ec);
    return !copy_ec;
}

nlohmann::json read_json(const std::filesystem::path& path)
{
    FILE* file = nullptr;
    if (fopen_s(&file, path.string().c_str(), "rb") != 0 || !file)
        return {};
    std::string text;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), file)) > 0)
        text.append(buf, n);
    fclose(file);
    if (text.empty())
        return {};
    try {
        return nlohmann::json::parse(text);
    } catch (...) {
        return {};
    }
}

bool is_command_file(const std::filesystem::path& path)
{
    const auto name = path.filename().string();
    if (name == "cmd.json")
        return true;
    return name.rfind("cmd-", 0) == 0 && path.extension() == ".json";
}

std::atomic<bool> g_local_stop{false};
std::string g_call_id;
std::mutex g_call_mu;
std::mutex g_live_brain_mu;
std::weak_ptr<LiveBrain> g_live_brain;

void bind_live_brain(const std::shared_ptr<LiveBrain>& brain)
{
    std::lock_guard lock(g_live_brain_mu);
    g_live_brain = brain;
}

void cancel_live_brain()
{
    std::shared_ptr<LiveBrain> brain;
    {
        std::lock_guard lock(g_live_brain_mu);
        brain = g_live_brain.lock();
    }
    if (brain)
        brain->cancel();
}
HANDLE g_live_mutex = nullptr;
std::atomic<std::uint64_t> g_share_ids{1};

bool json_active(const nlohmann::json& body)
{
    return body.is_object() && body.contains("active") && body["active"].is_boolean()
        && body["active"].get<bool>();
}

std::string json_text(const nlohmann::json& body, const char* key)
{
    if (!body.is_object() || !body.contains(key) || !body[key].is_string())
        return {};
    return body[key].get<std::string>();
}

bool try_live_lock()
{
    if (g_live_mutex)
        return true;
    HANDLE mutex = ::CreateMutexW(nullptr, FALSE, L"Local\\TanitGptLive");
    if (!mutex)
        return false;
    const DWORD wait = ::WaitForSingleObject(mutex, 0);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        ::CloseHandle(mutex);
        return false;
    }
    g_live_mutex = mutex;
    return true;
}

void release_live_lock()
{
    if (!g_live_mutex)
        return;
    ::ReleaseMutex(g_live_mutex);
    ::CloseHandle(g_live_mutex);
    g_live_mutex = nullptr;
}

struct PendingControls {
    std::mutex mu;
    std::optional<std::string> mute;
    std::optional<std::string> video;
    std::string video_input;
};

PendingControls g_pending;

std::string current_call_id()
{
    std::lock_guard lock(g_call_mu);
    return g_call_id;
}

bool enqueue_command(nlohmann::json body, std::string& err)
{
    static std::atomic<unsigned long> seq{0};
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream name;
    name << "cmd-" << std::setw(20) << std::setfill('0') << stamp
         << "-" << ::GetCurrentProcessId()
         << "-" << std::setw(10) << (seq.fetch_add(1) + 1) << ".json";
    const auto path = runtime_dir() / name.str();
    std::string call = current_call_id();
    if (call.empty())
        call = json_text(read_json(status_path()), "call_id");
    if (!call.empty() && !body.contains("call_id"))
        body["call_id"] = call;
    if (!write_json(path, body)) {
        err = "could not write Live command";
        return false;
    }
    return true;
}

void drop_stale_commands(std::filesystem::file_time_type started)
{
    std::error_code ec;
    if (!std::filesystem::exists(runtime_dir(), ec))
        return;
    for (const auto& entry : std::filesystem::directory_iterator(runtime_dir(), ec)) {
        if (ec || !entry.is_regular_file())
            continue;
        const auto path = entry.path();
        const auto name = path.filename().string();
        if (!is_command_file(path) && name.find(".json.claimed") == std::string::npos)
            continue;
        std::error_code time_ec;
        const auto written = entry.last_write_time(time_ec);
        if (!time_ec && written >= started)
            continue;
        std::filesystem::remove(path, ec);
    }
}

std::vector<nlohmann::json> claim_commands()
{
    std::vector<std::filesystem::path> pending;
    std::error_code ec;
    if (!std::filesystem::exists(runtime_dir(), ec))
        return {};
    for (const auto& entry : std::filesystem::directory_iterator(runtime_dir(), ec)) {
        if (ec || !entry.is_regular_file() || !is_command_file(entry.path()))
            continue;
        pending.push_back(entry.path());
    }
    std::sort(pending.begin(), pending.end());
    std::vector<nlohmann::json> claimed;
    for (const auto& path : pending) {
        auto held = path;
        held += ".claimed";
        std::filesystem::rename(path, held, ec);
        if (ec)
            continue;
        auto body = read_json(held);
        const auto want = current_call_id();
        const auto got = body.is_object() ? body.value("call_id", std::string{}) : std::string{};
        if (!body.is_object() || !body.contains("cmd") || want.empty() || got != want) {
            if (body.is_object() && !got.empty() && got != want) {
                std::error_code restore_ec;
                std::filesystem::rename(held, path, restore_ec);
                if (restore_ec)
                    std::filesystem::remove(held, ec);
            } else {
                std::filesystem::remove(held, ec);
            }
            continue;
        }
        std::filesystem::remove(held, ec);
        claimed.push_back(std::move(body));
    }
    return claimed;
}

bool startup_stop_requested()
{
    bool stop = g_local_stop.load();
    for (auto& cmd : claim_commands()) {
        const std::string kind = cmd.value("cmd", std::string{});
        if (kind == "stop") {
            stop = true;
            g_local_stop.store(true);
            continue;
        }
        std::lock_guard lock(g_pending.mu);
        if (kind == "mute")
            g_pending.mute = cmd.value("mute", std::string{});
        if (kind == "video") {
            g_pending.video = cmd.value("video", std::string{});
            if (cmd.contains("input"))
                g_pending.video_input = cmd.value("input", std::string{});
        }
    }
    return stop;
}

bool session_busy(std::string& active_session)
{
    const auto body = read_json(status_path());
    if (!json_active(body))
        return false;
    const unsigned long pid = body.contains("pid") && body["pid"].is_number_unsigned()
        ? body["pid"].get<unsigned long>() : 0u;
    if (!pid_alive(pid))
        return false;
    active_session = json_text(body, "session");
    if (active_session.empty())
        active_session = json_text(body, "call_id");
    return true;
}

std::string lower_copy(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains_ci(const std::string& hay, const char* needle)
{
    return lower_copy(hay).find(lower_copy(needle)) != std::string::npos;
}

std::string pick_device(const std::vector<pm::audio::DeviceInfo>& devices, const std::string& needle)
{
    if (devices.empty())
        return {};
    if (!needle.empty()) {
        for (const auto& device : devices)
            if (device.name == needle)
                return device.name;
        const std::string want = lower_copy(needle);
        for (const auto& device : devices)
            if (lower_copy(device.name).find(want) != std::string::npos)
                return device.name;
        return {};
    }
    for (const auto& device : devices)
        if (device.is_default)
            return device.name;
    return devices.front().name;
}

size_t curl_write(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

bool post_session(const std::string& url, const std::string& api_key, const std::string& body,
                  long& http, std::string& response, std::string& err)
{
    CURL* curl = curl_easy_init();
    if (!curl) {
        err = "curl_easy_init failed";
        return false;
    }
    struct curl_slist* headers = nullptr;
    const std::string auth = "Authorization: Bearer " + api_key;
    headers = curl_slist_append(headers, auth.c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (g_local_stop.load() || media::cli::cancel_requested()) ? 1 : 0;
        });
    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        err = curl_easy_strerror(rc);
        return false;
    }
    return true;
}

int even_down(int value, int cap)
{
    if (value < 2)
        return 2;
    if (value > cap)
        value = cap;
    return value & ~1;
}

void fit_size(int src_w, int src_h, int& dst_w, int& dst_h)
{
    dst_w = src_w;
    dst_h = src_h;
    if (dst_w > k_max_w || dst_h > k_max_h) {
        const double sx = static_cast<double>(k_max_w) / static_cast<double>(src_w);
        const double sy = static_cast<double>(k_max_h) / static_cast<double>(src_h);
        const double s = sx < sy ? sx : sy;
        dst_w = static_cast<int>(src_w * s);
        dst_h = static_cast<int>(src_h * s);
    }
    dst_w = even_down(dst_w, k_max_w);
    dst_h = even_down(dst_h, k_max_h);
}

std::vector<std::uint8_t> to_length_prefixed(const std::uint8_t* data, size_t size)
{
    const bool annex_b = size >= 4
        && ((data[0] == 0 && data[1] == 0 && data[2] == 1)
            || (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1));
    if (!annex_b)
        return {data, data + size};
    std::vector<std::uint8_t> out;
    size_t i = 0;
    while (i + 3 < size) {
        size_t start = std::string::npos;
        size_t mark = 0;
        for (size_t j = i; j + 3 < size; ++j) {
            if (data[j] == 0 && data[j + 1] == 0 && data[j + 2] == 1) {
                start = j + 3;
                mark = 3;
                break;
            }
            if (j + 4 < size && data[j] == 0 && data[j + 1] == 0 && data[j + 2] == 0 && data[j + 3] == 1) {
                start = j + 4;
                mark = 4;
                break;
            }
        }
        if (start == std::string::npos)
            break;
        size_t next = size;
        for (size_t j = start; j + 3 < size; ++j) {
            if (data[j] == 0 && data[j + 1] == 0 && (data[j + 2] == 1
                    || (j + 4 < size && data[j + 2] == 0 && data[j + 3] == 1))) {
                next = j;
                break;
            }
        }
        (void)mark;
        const size_t nal = next - start;
        if (nal == 0) {
            i = start;
            continue;
        }
        const std::uint32_t be = static_cast<std::uint32_t>(nal);
        out.push_back(static_cast<std::uint8_t>((be >> 24) & 0xff));
        out.push_back(static_cast<std::uint8_t>((be >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((be >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(be & 0xff));
        out.insert(out.end(), data + start, data + next);
        i = next;
    }
    return out;
}

class H264Encoder {
public:
    ~H264Encoder() { close(); }

    bool open(int width, int height, int fps, std::string& err)
    {
        close();
        width_ = width;
        height_ = height;
        const HRESULT started = ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(started)) {
            err = "MFStartup failed";
            return false;
        }
        mf_started_ = true;
        MFT_REGISTER_TYPE_INFO in_info{MFMediaType_Video, MFVideoFormat_NV12};
        MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Video, MFVideoFormat_H264};
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                  MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                                  &in_info, &out_info, &activates, &count);
        if (FAILED(hr) || count == 0 || !activates) {
            err = "no H.264 encoder";
            return false;
        }
        hr = activates[0]->ActivateObject(IID_PPV_ARGS(&encoder_));
        for (UINT32 i = 0; i < count; ++i)
            activates[i]->Release();
        ::CoTaskMemFree(activates);
        if (FAILED(hr) || !encoder_) {
            err = "H.264 encoder activate failed";
            return false;
        }
        IMFAttributes* attributes = nullptr;
        if (SUCCEEDED(encoder_->GetAttributes(&attributes)) && attributes) {
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            attributes->Release();
        }
        if (!set_type(width, height, fps, err))
            return false;
        ICodecAPI* codec = nullptr;
        if (SUCCEEDED(encoder_->QueryInterface(IID_PPV_ARGS(&codec))) && codec) {
            VARIANT value;
            ::VariantInit(&value);
            value.vt = VT_BOOL;
            value.boolVal = VARIANT_TRUE;
            codec->SetValue(&CODECAPI_AVLowLatencyMode, &value);
            value.vt = VT_UI4;
            value.ulVal = 0;
            codec->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &value);
            value.ulVal = static_cast<ULONG>(eAVEncCommonRateControlMode_CBR);
            codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &value);
            value.ulVal = 1500000;
            codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &value);
            codec->Release();
        }
        hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return SUCCEEDED(hr);
    }

    bool encode(const std::vector<std::uint8_t>& nv12, bool key,
                std::vector<std::uint8_t>& nal, std::string& err)
    {
        nal.clear();
        if (!encoder_) {
            err = "encoder is closed";
            return false;
        }
        if (key) {
            ICodecAPI* codec = nullptr;
            if (SUCCEEDED(encoder_->QueryInterface(IID_PPV_ARGS(&codec))) && codec) {
                VARIANT value;
                ::VariantInit(&value);
                value.vt = VT_UI4;
                value.ulVal = 1;
                codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &value);
                codec->Release();
            }
        }
        IMFSample* sample = nullptr;
        IMFMediaBuffer* buffer = nullptr;
        const DWORD bytes = static_cast<DWORD>(nv12.size());
        HRESULT hr = ::MFCreateMemoryBuffer(bytes, &buffer);
        if (FAILED(hr)) {
            err = "MFCreateMemoryBuffer failed";
            return false;
        }
        BYTE* dest = nullptr;
        hr = buffer->Lock(&dest, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
            memcpy(dest, nv12.data(), nv12.size());
            buffer->Unlock();
            buffer->SetCurrentLength(bytes);
        }
        hr = ::MFCreateSample(&sample);
        if (SUCCEEDED(hr))
            hr = sample->AddBuffer(buffer);
        buffer->Release();
        if (FAILED(hr)) {
            if (sample)
                sample->Release();
            err = "encoder input sample failed";
            return false;
        }
        const LONGLONG duration = 10'000'000LL / k_fps;
        sample->SetSampleTime(stamp_);
        sample->SetSampleDuration(duration);
        stamp_ += duration;
        hr = encoder_->ProcessInput(0, sample, 0);
        sample->Release();
        if (FAILED(hr)) {
            err = "ProcessInput failed";
            return false;
        }
        MFT_OUTPUT_STREAM_INFO info{};
        encoder_->GetOutputStreamInfo(0, &info);
        for (;;) {
            IMFSample* out_sample = nullptr;
            IMFMediaBuffer* out_buffer = nullptr;
            const DWORD cap = info.cbSize ? info.cbSize : bytes;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                if (FAILED(::MFCreateMemoryBuffer(cap, &out_buffer)) || !out_buffer) {
                    err = "MFCreateMemoryBuffer failed";
                    return false;
                }
                if (FAILED(::MFCreateSample(&out_sample)) || !out_sample) {
                    out_buffer->Release();
                    err = "MFCreateSample failed";
                    return false;
                }
                out_sample->AddBuffer(out_buffer);
            }
            MFT_OUTPUT_DATA_BUFFER out{};
            out.dwStreamID = 0;
            out.pSample = out_sample;
            DWORD status = 0;
            hr = encoder_->ProcessOutput(0, 1, &out, &status);
            (void)status;
            if (out.pEvents)
                out.pEvents->Release();
            const auto release_out = [&] {
                if (out.pSample && out.pSample != out_sample)
                    out.pSample->Release();
                if (out_sample)
                    out_sample->Release();
                if (out_buffer)
                    out_buffer->Release();
            };
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                release_out();
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                release_out();
                err = "encoder stream changed";
                return false;
            }
            if (FAILED(hr) || !out.pSample) {
                release_out();
                err = "ProcessOutput failed";
                return false;
            }
            IMFMediaBuffer* locked = nullptr;
            if (SUCCEEDED(out.pSample->ConvertToContiguousBuffer(&locked)) && locked) {
                BYTE* raw = nullptr;
                DWORD length = 0;
                if (SUCCEEDED(locked->Lock(&raw, nullptr, &length))) {
                    if (raw && length) {
                        auto prefixed = to_length_prefixed(raw, length);
                        nal.insert(nal.end(), prefixed.begin(), prefixed.end());
                    }
                    locked->Unlock();
                }
                locked->Release();
            }
            release_out();
            if ((out.dwStatus & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) == 0)
                break;
        }
        return true;
    }

    void close()
    {
        if (encoder_) {
            encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            encoder_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            encoder_->Release();
            encoder_ = nullptr;
        }
        if (mf_started_) {
            ::MFShutdown();
            mf_started_ = false;
        }
    }

private:
    bool set_type(int width, int height, int fps, std::string& err)
    {
        IMFMediaType* out_type = nullptr;
        HRESULT hr = ::MFCreateMediaType(&out_type);
        if (FAILED(hr)) {
            err = "output media type failed";
            return false;
        }
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out_type->SetUINT32(MF_MT_AVG_BITRATE, 1500000);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ::MFSetAttributeSize(out_type, MF_MT_FRAME_SIZE, width, height);
        ::MFSetAttributeRatio(out_type, MF_MT_FRAME_RATE, fps, 1);
        ::MFSetAttributeRatio(out_type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = encoder_->SetOutputType(0, out_type, 0);
        out_type->Release();
        if (FAILED(hr)) {
            err = "SetOutputType failed";
            return false;
        }
        IMFMediaType* in_type = nullptr;
        hr = ::MFCreateMediaType(&in_type);
        if (FAILED(hr) || !in_type) {
            err = "input media type failed";
            return false;
        }
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ::MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, width, height);
        ::MFSetAttributeRatio(in_type, MF_MT_FRAME_RATE, fps, 1);
        ::MFSetAttributeRatio(in_type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = encoder_->SetInputType(0, in_type, 0);
        in_type->Release();
        if (FAILED(hr)) {
            err = "SetInputType failed";
            return false;
        }
        return true;
    }

    IMFTransform* encoder_ = nullptr;
    bool mf_started_ = false;
    int width_ = 0;
    int height_ = 0;
    LONGLONG stamp_ = 0;
};

class RtpPaddingStrip : public rtc::MediaHandler {
public:
    void incoming(rtc::message_vector& messages, const rtc::message_callback&) override
    {
        for (auto& message : messages) {
            if (!message || message->type == rtc::Message::Control || message->size() < 13)
                continue;
            auto* bytes = reinterpret_cast<unsigned char*>(message->data());
            if ((bytes[0] & 0x20) == 0)
                continue;
            std::size_t header = 12u + static_cast<std::size_t>(bytes[0] & 0x0f) * 4u;
            if ((bytes[0] & 0x10) != 0) {
                if (message->size() < header + 4)
                    continue;
                const std::size_t ext = (static_cast<std::size_t>(bytes[header + 2]) << 8
                    | bytes[header + 3]) * 4u;
                header += 4u + ext;
            }
            const std::size_t pad = bytes[message->size() - 1];
            if (header >= message->size() || pad == 0 || pad >= message->size() - header)
                continue;
            bytes[0] = static_cast<unsigned char>(bytes[0] & ~0x20);
            message->resize(message->size() - pad);
        }
    }
};

struct LatestFrame {
    std::mutex mu;
    pm::video::VideoFrame frame;
    bool fresh = false;
    std::uint64_t generation = 0;
    std::chrono::steady_clock::time_point captured{};
};

bool answer_has_video(const std::string& sdp)
{
    const std::string lower = lower_copy(sdp);
    const auto pos = lower.find("m=video");
    if (pos == std::string::npos)
        return false;
    const auto next = lower.find("\nm=", pos + 1);
    const auto section = lower.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
    if (section.rfind("m=video 0", 0) == 0 || section.find("\nm=video 0") != std::string::npos)
        return false;
    if (section.find("m=video 0 ") != std::string::npos)
        return false;
    if (section.find("a=inactive") != std::string::npos)
        return false;
    return section.find("h264") != std::string::npos;
}

LRESULT CALLBACK marker_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = ::BeginPaint(hwnd, &ps);
        RECT rect{};
        ::GetClientRect(hwnd, &rect);
        ::FillRect(dc, &rect, static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, RGB(0, 0, 0));
        HFONT font = ::CreateFontW(72, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ old = ::SelectObject(dc, font);
        ::DrawTextA(dc, marker_code.c_str(), -1, &rect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SelectObject(dc, old);
        ::DeleteObject(font);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_CLOSE) {
        ::DestroyWindow(hwnd);
        return 0;
    }
    if (msg == WM_DESTROY) {
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

class MarkerWindow {
public:
    ~MarkerWindow() { stop(); }

    bool start(std::string& err)
    {
        ready_ = false;
        thread_ = std::thread([this] { loop(); });
        for (int i = 0; i < 50 && !ready_; ++i)
            ::Sleep(20);
        if (!hwnd_) {
            if (thread_.joinable())
                thread_.join();
            err = "marker window did not open";
            return false;
        }
        return true;
    }

    void stop()
    {
        if (hwnd_)
            ::PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        if (thread_.joinable())
            thread_.join();
        hwnd_ = nullptr;
    }

private:
    void loop()
    {
        WNDCLASSW cls{};
        cls.lpfnWndProc = marker_proc;
        cls.hInstance = ::GetModuleHandleW(nullptr);
        cls.lpszClassName = L"TanitLiveMarker";
        cls.hbrBackground = static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH));
        ::RegisterClassW(&cls);
        hwnd_ = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, cls.lpszClassName, L"TANIT-LIVE",
                                   WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                   60, 60, 980, 560, nullptr, nullptr, cls.hInstance, nullptr);
        if (!hwnd_) {
            ready_ = true;
            return;
        }
        ::ShowWindow(hwnd_, SW_SHOW);
        ::UpdateWindow(hwnd_);
        ready_ = true;
        MSG msg;
        while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        hwnd_ = nullptr;
    }

    std::thread thread_;
    std::atomic<bool> ready_{false};
    HWND hwnd_ = nullptr;
};

std::string live_url(const std::string& base)
{
    std::string root = base.empty() ? "https://api.openai.com/v1" : base;
    while (!root.empty() && root.back() == '/')
        root.pop_back();
    if (root.size() >= 5 && root.substr(root.size() - 5) == "/live")
        return root + "/sessions";
    return root + "/live/sessions";
}

void note_event(const nlohmann::json& event, std::string& assistant, std::atomic<bool>& saw_marker,
                std::atomic<bool>& remote_closed, std::atomic<int>& usage_seconds,
                std::string& closed_reason)
{
    if (!event.is_object())
        return;
    const std::string type = event.value("type", std::string{});
    if (type == "session.usage.updated") {
        const auto usage = event.value("usage", nlohmann::json::object());
        if (usage.contains("seconds") && usage["seconds"].is_number())
            usage_seconds.store(static_cast<int>(usage["seconds"].get<double>()));
        return;
    }
    if (type == "session.closed") {
        const auto usage = event.value("usage", nlohmann::json::object());
        if (usage.contains("seconds") && usage["seconds"].is_number())
            usage_seconds.store(static_cast<int>(usage["seconds"].get<double>()));
        closed_reason = event.value("reason", std::string{});
        remote_closed.store(true);
        std::cout << "\n[live] session.closed";
        if (usage_seconds.load() >= 0)
            std::cout << " usage.seconds=" << usage_seconds.load();
        if (!closed_reason.empty())
            std::cout << " reason=" << closed_reason;
        std::cout << "\n" << std::flush;
        return;
    }
    if (type == "session.output_transcript.delta" && event.contains("delta") && event["delta"].is_string()) {
        const std::string bit = event["delta"].get<std::string>();
        assistant += bit;
        std::cout << bit << std::flush;
        if (!marker_code.empty() && assistant.find(marker_code) != std::string::npos)
            saw_marker.store(true);
        return;
    }
    if (type == "error" || type.find(".error") != std::string::npos) {
        const std::string dumped = event.dump();
        std::cout << "[live] " << dumped.substr(0, 500) << "\n" << std::flush;
    } else if (!type.empty() && type != "session.updated" && type != "session.usage.updated"
               && type != "session.input_transcript.delta"
               && type != "session.started" && type != "session.resumed" && type != "session.paused"
               && type != "session.delegation.created"
               && type != "session.thinking.appended" && type != "session.instructions.appended"
               && type != "session.commentary.appended"
               && type != "session.input_audio.muted" && type != "session.input_audio.unmuted") {
        std::cout << "[live] " << type << "\n" << std::flush;
    }
}

} // namespace

std::filesystem::path runtime_dir()
{
    return media::settings::get_config_dir() / "gpt-live";
}

std::filesystem::path status_path()
{
    return runtime_dir() / "status.json";
}

std::filesystem::path command_path()
{
    return runtime_dir() / "cmd.json";
}

namespace {

constexpr std::size_t k_max_jpeg_bytes = 2 * 1024 * 1024;
constexpr int k_max_decode_w = 1920;
constexpr int k_max_decode_h = 1080;

struct TabMailbox {
    std::mutex mu;
    std::condition_variable cv;
    pm::video::VideoFrame frame;
    std::uint64_t gen = 0;
    std::uint64_t share_gen = 0;
    std::uint64_t seq = 0;
    std::string call_id;
    bool sharing = false;
};

TabMailbox g_tab;

void clear_tab_mailbox()
{
    std::lock_guard lock(g_tab.mu);
    g_tab.sharing = false;
    g_tab.frame = {};
    g_tab.gen = 0;
    g_tab.seq = 0;
    g_tab.cv.notify_all();
}

void begin_tab_share(const std::string& call_id)
{
    std::lock_guard lock(g_tab.mu);
    g_tab.sharing = true;
    g_tab.share_gen = g_share_ids.fetch_add(1);
    g_tab.call_id = call_id;
    g_tab.frame = {};
    g_tab.gen = 0;
    g_tab.seq = 0;
}

class TabFrameSource final : public pm::video::IFrameSource {
public:
    ~TabFrameSource() override { stop(); }

    void start(int, int, int, Callback cb) override
    {
        stop();
        running_.store(true);
        worker_ = std::thread([this, cb = std::move(cb)]() {
            std::uint64_t seen = 0;
            while (running_.load()) {
                pm::video::VideoFrame frame;
                {
                    std::unique_lock lock(g_tab.mu);
                    g_tab.cv.wait_for(lock, std::chrono::milliseconds(50), [&] {
                        return !running_.load() || (g_tab.sharing && g_tab.gen != seen && g_tab.frame.width > 0);
                    });
                    if (!running_.load())
                        break;
                    if (g_tab.sharing && g_tab.gen != seen && g_tab.frame.width > 0) {
                        seen = g_tab.gen;
                        frame = g_tab.frame;
                    }
                }
                if (frame.width > 0 && cb)
                    cb(frame);
            }
        });
        desc_ = "chrome:tab";
    }

    void stop() noexcept override
    {
        running_.store(false);
        g_tab.cv.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    bool is_running() const noexcept override { return running_.load(); }
    std::string description() const override { return desc_; }

private:
    std::atomic<bool> running_{false};
    std::thread worker_;
    std::string desc_;
};

bool is_tab_spec(const std::string& spec)
{
    return live_is_tab_spec(spec);
}

} // namespace

int push_tab_frame(const std::uint8_t* jpeg, std::size_t size, std::string& err)
{
    return push_tab_frame(jpeg, size, err, {}, 0, 0);
}

int push_tab_frame(const std::uint8_t* jpeg, std::size_t size, std::string& err,
                   const std::string& call_id, std::uint64_t generation, std::uint64_t seq)
{
    if (!jpeg || size < 4) {
        err = "tab frame is empty";
        return 1;
    }
    if (size > k_max_jpeg_bytes) {
        err = "tab frame is too large";
        return 1;
    }
    std::uint64_t share_gen = 0;
    {
        std::lock_guard lock(g_tab.mu);
        if (!g_tab.sharing) {
            err = "tab sharing is off";
            return 1;
        }
        if (call_id.empty() || generation == 0 || seq == 0) {
            err = "tab frame is missing call identity";
            return 1;
        }
        if (call_id != g_tab.call_id) {
            err = "tab frame is for another call";
            return 1;
        }
        if (generation != g_tab.share_gen) {
            err = "tab frame generation is stale";
            return 1;
        }
        if (seq <= g_tab.seq) {
            err = "tab frame sequence is stale";
            return 1;
        }
        share_gen = g_tab.share_gen;
    }
    pm::video::VideoFrame frame;
    if (!pm::video::load_frame_bytes(jpeg, size, frame, err) || frame.width <= 0) {
        if (err.empty())
            err = "tab frame did not decode";
        return 1;
    }
    if (frame.width > k_max_decode_w || frame.height > k_max_decode_h) {
        err = "tab frame is too large";
        return 1;
    }
    {
        std::lock_guard lock(g_tab.mu);
        if (!g_tab.sharing || g_tab.share_gen != share_gen || g_tab.call_id != call_id) {
            err = "tab sharing changed during decode";
            return 1;
        }
        if (seq <= g_tab.seq) {
            err = "tab frame sequence is stale";
            return 1;
        }
        g_tab.frame = std::move(frame);
        ++g_tab.gen;
        g_tab.seq = seq;
        g_tab.cv.notify_all();
    }
    return 0;
}

std::uint64_t tab_share_generation()
{
    std::lock_guard lock(g_tab.mu);
    return g_tab.sharing ? g_tab.share_gen : 0;
}

std::string active_call_id()
{
    return current_call_id();
}

int request_video(const std::string& state, const std::string& input, std::string& err)
{
    const std::string which = lower_copy(state);
    if (which != "on" && which != "off") {
        err = "video state must be on or off";
        return 1;
    }
    nlohmann::json cmd{{"cmd", "video"}, {"video", which}};
    if (!input.empty())
        cmd["input"] = input;
    if (!enqueue_command(cmd, err))
        return 1;
    std::cout << "llm agent --live-video: " << which << "\n";
    return 0;
}

int request_mute(const std::string& state, std::string& err)
{
    const std::string which = lower_copy(state);
    if (which != "on" && which != "off") {
        err = "mute state must be on or off";
        return 1;
    }
    if (!enqueue_command({{"cmd", "mute"}, {"mute", which}}, err))
        return 1;
    std::cout << "llm agent --live-mute: " << which << "\n";
    return 0;
}

int request_stop(std::string& err)
{
    g_local_stop.store(true);
    cancel_live_brain();
    if (!enqueue_command({{"cmd", "stop"}}, err))
        return 1;
    std::cout << "llm agent --live-stop: signal sent\n";
    return 0;
}

int request_cancel_brain()
{
    cancel_live_brain();
    return 0;
}

int print_status(bool as_json, std::string& err)
{
    (void)err;
    const auto body = read_json(status_path());
    if (!body.is_object()) {
        std::cout << "llm agent --live-status: no GPT-Live session\n";
        return 0;
    }
    const unsigned long pid = body.value("pid", 0u);
    const bool active = body.value("active", false) && pid_alive(pid);
    if (as_json) {
        nlohmann::json out = body.is_object() ? body : nlohmann::json::object();
        out["active"] = active;
        std::cout << out.dump(2) << "\n";
        return 0;
    }
    if (!active) {
        std::cout << "llm agent --live-status: no GPT-Live session\n";
        return 0;
    }
    std::cout << "live: yes\n"
              << "session: " << body.value("session", std::string{}) << "\n"
              << "model: " << body.value("model", std::string{}) << "\n"
              << "video: " << body.value("video", std::string{"off"}) << "\n"
              << "device: " << body.value("device", std::string{}) << "\n"
              << "audio: " << body.value("audio", std::string{}) << "\n"
              << "offer_video: " << (body.value("offer_video", false) ? "yes" : "no") << "\n"
              << "answer_video: " << (body.value("answer_video", false) ? "yes" : "no") << "\n";
    if (body.contains("usage_seconds") && body["usage_seconds"].is_number())
        std::cout << "usage.seconds: " << body["usage_seconds"].get<int>() << "\n";
    return 0;
}

int begin_call(std::string& call_id, std::string& err)
{
    if (!try_live_lock()) {
        err = "GPT-Live is already running";
        return 1;
    }
    std::string busy_session;
    if (session_busy(busy_session)) {
        release_live_lock();
        err = busy_session.empty()
            ? "GPT-Live is already running"
            : ("GPT-Live is already running: " + busy_session);
        return 1;
    }
    const auto session_started_at = std::filesystem::file_time_type::clock::now();
    if (call_id.empty()) {
        call_id = "live-" + std::to_string(::GetCurrentProcessId()) + "-"
            + std::to_string(::GetTickCount64());
    }
    {
        std::lock_guard lock(g_call_mu);
        g_call_id = call_id;
    }
    if (!write_json(status_path(), {
            {"active", true},
            {"state", "connecting"},
            {"pid", static_cast<unsigned long>(::GetCurrentProcessId())},
            {"call_id", call_id},
            {"session", ""},
            {"video", "off"},
        })) {
        err = "could not reserve GPT-Live status";
        std::lock_guard lock(g_call_mu);
        if (g_call_id == call_id)
            g_call_id.clear();
        release_live_lock();
        return 1;
    }
    drop_stale_commands(session_started_at);
    {
        std::lock_guard lock(g_pending.mu);
        g_pending.mute.reset();
        g_pending.video.reset();
        g_pending.video_input.clear();
    }
    return 0;
}

void abandon_call(const std::string& call_id)
{
    const auto body = read_json(status_path());
    if (json_text(body, "call_id") == call_id && json_active(body)
        && json_text(body, "state") == "connecting") {
        write_json(status_path(), {
            {"active", false},
            {"state", "failed"},
            {"pid", 0},
            {"call_id", call_id},
        });
    }
    std::lock_guard lock(g_call_mu);
    if (g_call_id == call_id)
        g_call_id.clear();
    g_local_stop.store(false);
    release_live_lock();
}

int run(const Request& request, std::string& err)
{
    std::string call_id = request.call_id;
    const auto reserved = read_json(status_path());
    const bool already = json_active(reserved)
        && json_text(reserved, "call_id") == call_id
        && !call_id.empty()
        && reserved.contains("pid") && reserved["pid"].is_number_unsigned()
        && reserved["pid"].get<unsigned long>() == static_cast<unsigned long>(::GetCurrentProcessId());
    if (request.api_key.empty()) {
        err = "no OpenAI API key. Pass --preset OpenAI or --api-key";
        if (already)
            abandon_call(call_id);
        return 1;
    }
    if (!already && begin_call(call_id, err) != 0)
        return 1;
    struct SessionClear {
        std::string id;
        ~SessionClear()
        {
            const auto body = read_json(status_path());
            if (json_text(body, "call_id") == id && json_active(body)) {
                write_json(status_path(), {
                    {"active", false},
                    {"state", "failed"},
                    {"pid", 0},
                    {"call_id", id},
                });
            }
            std::lock_guard lock(g_call_mu);
            if (g_call_id == id)
                g_call_id.clear();
            clear_tab_mailbox();
            release_live_lock();
        }
    } session_clear{call_id};
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = com == S_OK || com == S_FALSE;

    MarkerWindow marker;
    std::string video_input = request.video_input;
    bool video_on = request.video_on;
    if (request.marker) {
        marker_code = fresh_marker_code();
        if (!marker.start(err)) {
            if (com_owned)
                ::CoUninitialize();
            return 1;
        }
        if (video_input.empty())
            video_input = "screen:0:wintitle=TANIT-LIVE*";
        video_on = true;
        std::cout << "llm agent --live: marker window is up\n";
    }

    std::string audio_kind = lower_copy(request.audio_source);
    if (audio_kind != "desktop" && audio_kind != "mix")
        audio_kind = "mic";
    const auto mics = pm::audio::enumerate_capture_devices();
    const auto loops = pm::audio::enumerate_loopback_devices();
    const std::string mic_name = pick_device(mics, request.mic_device);
    const std::string loop_name = pick_device(loops, request.desktop_device);
    if ((audio_kind == "mic" || audio_kind == "mix") && mic_name.empty()) {
        err = "no microphone";
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    if ((audio_kind == "desktop" || audio_kind == "mix") && loop_name.empty()) {
        err = "no desktop loopback device";
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }

    nlohmann::json sources = nlohmann::json::array();
    if (audio_kind == "mic" || audio_kind == "mix")
        sources.push_back({{"spec", "mic:" + mic_name}, {"gain", request.mic_gain}});
    if (audio_kind == "desktop" || audio_kind == "mix")
        sources.push_back({{"spec", "loopback:" + loop_name}, {"gain", request.desktop_gain}});
    pm::audio::SourceHost audio;
    const auto started = audio.start({
        {"sampleRate", 48000},
        {"bits", 16},
        {"sources", sources},
    });
    if (started.status >= 400) {
        err = started.body.value("error", std::string{"audio source failed"});
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    const std::string audio_label = started.body.value("current", audio_kind);

    std::atomic<bool> stop{false};
    LatestFrame latest;
    std::atomic<std::uint64_t> video_gen{0};
    auto retire_video = [&] {
        video_gen.fetch_add(1, std::memory_order_acq_rel);
        clear_tab_mailbox();
        std::lock_guard<std::mutex> lock(latest.mu);
        latest.fresh = false;
        latest.frame = {};
        latest.generation = 0;
    };
    std::string source_desc = video_input.empty() ? "(negotiated, off)" : video_input;
    std::unique_ptr<pm::video::IFrameSource> frames;
    auto attach_source = [&](const std::string& spec, std::string& why) -> bool {
        retire_video();
        if (frames)
            frames->stop();
        frames.reset();
        if (spec.empty()) {
            source_desc = "(off)";
            return true;
        }
        const std::uint64_t gen = video_gen.load(std::memory_order_acquire);
        try {
            if (is_tab_spec(spec))
                begin_tab_share(call_id);
            frames = is_tab_spec(spec)
                ? std::unique_ptr<pm::video::IFrameSource>(std::make_unique<TabFrameSource>())
                : pm::video::make_frame_source(spec);
            frames->start(k_max_w, k_max_h, k_fps, [&, gen](const pm::video::VideoFrame& frame) {
                if (video_gen.load(std::memory_order_acquire) != gen)
                    return;
                std::lock_guard<std::mutex> lock(latest.mu);
                if (video_gen.load(std::memory_order_relaxed) != gen)
                    return;
                latest.frame = frame;
                latest.fresh = true;
                latest.generation = gen;
                latest.captured = std::chrono::steady_clock::now();
            });
            source_desc = frames->description();
            return true;
        } catch (const std::exception& ex) {
            why = ex.what();
            frames.reset();
            source_desc = "(off)";
            return false;
        }
    };
    if (video_on && !video_input.empty()) {
        if (!attach_source(video_input, err)) {
            audio.stop();
            if (com_owned)
                ::CoUninitialize();
            return 1;
        }
    }

    rtc::InitLogger(rtc::LogLevel::Warning);
    rtc::Configuration config;
    config.iceServers.emplace_back("stun:stun.l.google.com:19302");
    config.disableAutoNegotiation = true;
    auto peer = std::make_shared<rtc::PeerConnection>(config);

    const auto video_mid = "video";
    rtc::Description::Video video(video_mid, rtc::Description::Direction::SendOnly);
    video.addH264Codec(102);
    video.addSSRC(1, "video", "tanit-live", "video");
    auto video_track = peer->addTrack(video);
    auto video_rtp = std::make_shared<rtc::RtpPacketizationConfig>(
        1, "video", 102, rtc::H264RtpPacketizer::defaultClockRate);
    auto video_packetizer = std::make_shared<rtc::H264RtpPacketizer>(
        rtc::NalUnit::Separator::Length, video_rtp);
    video_packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(video_rtp));
    video_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
    video_track->setMediaHandler(video_packetizer);

    rtc::Description::Audio audio_desc("audio", rtc::Description::Direction::SendRecv);
    audio_desc.addOpusCodec(111);
    audio_desc.addSSRC(2, "audio", "tanit-live", "audio");
    auto audio_track = peer->addTrack(audio_desc);
    auto audio_rtp = std::make_shared<rtc::RtpPacketizationConfig>(
        2, "audio", 111, rtc::OpusRtpPacketizer::DefaultClockRate);
    auto audio_packetizer = std::make_shared<rtc::OpusRtpPacketizer>(audio_rtp);
    audio_packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(audio_rtp));
    audio_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
    audio_packetizer->addToChain(std::make_shared<rtc::OpusRtpDepacketizer>());
    audio_packetizer->addToChain(std::make_shared<RtpPaddingStrip>());
    audio_track->setMediaHandler(audio_packetizer);

    auto speaker = std::make_shared<pm::audio::SinkHost>();
    const auto speaker_started = speaker->start(nlohmann::json::object());
    std::string speaker_name;
    auto opus_in = std::make_shared<pm::audio::opus_stream::Decoder>();
    auto played = std::make_shared<std::atomic<int>>(0);
    if (speaker_started.status >= 400 || !opus_in->open(48000, 2)) {
        const std::string why = speaker_started.body.value("error", std::string{"opus playback failed"});
        std::cout << "[live] speaker: " << why << "\n" << std::flush;
    } else {
        speaker_name = speaker_started.body.value("device", std::string{"default"});
        auto warned = std::make_shared<std::atomic<bool>>(false);
        audio_track->onFrame([speaker, opus_in, played, warned](rtc::binary data, rtc::FrameInfo) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
            auto pcm = opus_in->decode_flex(bytes, data.size());
            if (pcm.size() < 2) {
                if (!warned->exchange(true))
                    std::cout << "\n[live] speaker packet not decoded (" << data.size() << " bytes)\n" << std::flush;
                return;
            }
            const int frames = static_cast<int>(pcm.size() / 2);
            speaker->push(pcm.data(), frames, 48000, 2);
            played->fetch_add(frames, std::memory_order_relaxed);
        });
    }

    auto events = peer->createDataChannel("oai-events");
    std::string assistant;
    std::string user_said;
    std::string user_turn;
    bool assistant_open = false;
    std::mutex transcript_mu;
    std::atomic<std::int64_t> user_delta_ms{0};
    std::atomic<std::int64_t> asst_delta_ms{0};
    std::atomic<std::int64_t> user_finish_due_ms{0};
    auto live_now_ms = []() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    std::mutex event_mu;
    std::atomic<int> event_seq{0};
    std::atomic<bool> saw_marker{false};
    std::atomic<bool> session_started{false};
    std::atomic<bool> remote_closed{false};
    std::atomic<bool> sharing{false};
    std::atomic<bool> share_dirty{true};
    std::atomic<bool> mic_muted{false};
    std::atomic<bool> mute_dirty{false};
    std::atomic<int> usage_seconds{-1};
    std::string closed_reason;
    std::string session_id;
    auto send_live = [&](nlohmann::json body) {
        if (!events->isOpen())
            return;
        if (!body.contains("event_id"))
            body["event_id"] = "tanit-" + std::to_string(event_seq.fetch_add(1) + 1);
        std::lock_guard<std::mutex> lock(event_mu);
        try {
            events->send(body.dump());
        } catch (const std::exception& ex) {
            logger::warn(std::string("gpt-live event: ") + ex.what());
        }
    };
    auto announce_share = [&](bool on) {
        send_live({
            {"type", "session.thinking.append"},
            {"delegation_id", nullptr},
            {"content", on ? k_share_on_think : k_share_off_think},
        });
        send_live({
            {"type", "session.instructions.append"},
            {"delegation_id", nullptr},
            {"content", on ? k_share_on_instr : k_share_off_instr},
        });
        logger::debug(std::string("gpt-live share ") + (on ? "on" : "off"));
    };

    std::shared_ptr<LiveBrain> brain;
    std::mutex brain_mu;
    std::unordered_set<std::string> seen_delegations;
    struct TranscriptBit {
        std::string speaker;
        std::string text;
    };
    std::vector<TranscriptBit> transcript;
    auto append_transcript = [&](const std::string& speaker, const std::string& bit) {
        if (bit.empty())
            return;
        if (!transcript.empty() && transcript.back().speaker == speaker)
            transcript.back().text = clip_tail(transcript.back().text + bit, k_transcript_keep);
        else
            transcript.push_back({speaker, clip_tail(bit, k_transcript_keep)});
        while (transcript.size() > 24)
            transcript.erase(transcript.begin());
        if (speaker == "User")
            user_said = clip_tail(user_said + bit, k_transcript_keep);
        else
            assistant = clip_tail(assistant + bit, k_transcript_keep);
    };
    auto emit_transcript = [&](TranscriptEvent kind, const std::string& text) {
        if (request.on_transcript)
            request.on_transcript(kind, text);
    };
    auto finish_user_turn = [&]() {
        user_finish_due_ms.store(0);
        std::string text;
        {
            std::lock_guard<std::mutex> lock(transcript_mu);
            text.swap(user_turn);
        }
        if (text.empty())
            return;
        std::cout << "\n[you] " << text << "\n" << std::flush;
        emit_transcript(TranscriptEvent::UserDone, text);
    };
    auto finish_assistant_turn = [&]() {
        {
            std::lock_guard<std::mutex> lock(transcript_mu);
            if (!assistant_open)
                return;
            assistant_open = false;
        }
        emit_transcript(TranscriptEvent::AssistantDone, {});
    };
    if (!request.brain.api_key.empty()) {
        brain = std::make_shared<LiveBrain>(
            request,
            [&](const std::string& delegated_id, const std::string& output_json) {
                nlohmann::json out;
                try {
                    out = nlohmann::json::parse(output_json);
                } catch (...) {
                    out = {{"status", "error"}, {"error", "agent result was not JSON"}};
                }
                std::string spoken = out.value("summary", std::string{});
                if (spoken.empty())
                    spoken = out.value("note", std::string{});
                if (spoken.empty())
                    spoken = out.value("error", std::string{});
                if (spoken.empty())
                    spoken = out.value("status", std::string{"The task finished."});
                send_live({
                    {"type", "session.commentary.append"},
                    {"delegation_id", delegated_id},
                    {"content", clip_append(std::move(spoken))},
                });
            });
        brain->set_share(video_on ? video_input : std::string{}, video_on);
        bind_live_brain(brain);
        logger::debug("gpt-live brain ready");
    } else {
        logger::debug("gpt-live brain skipped: no text agent key");
    }
    events->onMessage(nullptr, [&](std::string message) {
        nlohmann::json event;
        try {
            event = nlohmann::json::parse(message);
        } catch (...) {
            return;
        }
        if (!event.is_object())
            return;
        const std::string type = event.value("type", std::string{});
        if (type == "session.started" || type == "session.resumed") {
            session_started.store(true);
            share_dirty.store(true);
            if (mic_muted.load())
                mute_dirty.store(true);
            std::cout << "\n[live] " << type << "\n" << std::flush;
        }
        if (type == "session.paused")
            std::cout << "\n[live] session.paused\n" << std::flush;
        if (type == "session.input_transcript.delta" && event.contains("delta") && event["delta"].is_string()) {
            std::string pending;
            {
                std::lock_guard<std::mutex> lock(transcript_mu);
                const auto bit = event["delta"].get<std::string>();
                append_transcript("User", bit);
                user_turn += bit;
                pending = user_turn;
            }
            emit_transcript(TranscriptEvent::UserDelta, pending);
            user_delta_ms.store(live_now_ms());
            user_finish_due_ms.store(0);
        }
        if (type == "session.input_transcript.done" || type == "session.input_audio.speech_stopped")
            user_finish_due_ms.store(live_now_ms() + 400);
        if (type == "session.delegation.created") {
            const auto delegation = event.value("delegation", nlohmann::json::object());
            const std::string id = delegation.value("id", std::string{});
            const std::string target = delegation.value("target", std::string{"client"});
            if (!id.empty() && target == "client") {
                {
                    std::lock_guard lock(brain_mu);
                    if (!seen_delegations.insert(id).second)
                        return;
                }
                send_live({
                    {"type", "session.thinking.append"},
                    {"delegation_id", id},
                    {"content", "Working on that."},
                });
                std::string goal;
                {
                    std::lock_guard<std::mutex> lock(transcript_mu);
                    goal = "The user is on a live voice call. Handle their latest request.\n";
                    for (const auto& bit : transcript)
                        goal += bit.speaker + ": " + bit.text + "\n";
                }
                logger::debug("gpt-live delegation " + id);
                std::shared_ptr<LiveBrain> owner;
                {
                    std::lock_guard lock(brain_mu);
                    owner = brain;
                }
                if (owner)
                    owner->handle(id, goal);
                else
                    send_live({
                        {"type", "session.commentary.append"},
                        {"delegation_id", id},
                        {"content", "I cannot run that task from this session."},
                    });
            }
        }
        std::string assistant_copy;
        {
            std::lock_guard<std::mutex> lock(transcript_mu);
            assistant_copy = assistant;
        }
        note_event(event, assistant_copy, saw_marker, remote_closed, usage_seconds, closed_reason);
        if (type == "session.output_transcript.delta" && event.contains("delta") && event["delta"].is_string()) {
            const auto bit = event["delta"].get<std::string>();
            {
                std::lock_guard<std::mutex> lock(transcript_mu);
                append_transcript("Assistant", bit);
                assistant_open = true;
            }
            asst_delta_ms.store(live_now_ms());
            emit_transcript(TranscriptEvent::AssistantDelta, bit);
        }
        if (type == "session.output_transcript.done")
            finish_assistant_turn();
        if (type == "session.closed") {
            finish_user_turn();
            finish_assistant_turn();
        }
    });

    std::mutex gather_mu;
    std::condition_variable gather_cv;
    bool gathered = false;
    peer->onGatheringStateChange([&](rtc::PeerConnection::GatheringState state) {
        if (state == rtc::PeerConnection::GatheringState::Complete) {
            std::lock_guard<std::mutex> lock(gather_mu);
            gathered = true;
            gather_cv.notify_all();
        }
    });
    peer->setLocalDescription(rtc::Description::Type::Offer);
    {
        const auto gather_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < gather_deadline) {
            if (startup_stop_requested() || media::cli::cancel_requested()) {
                err = "stopped during startup";
                audio.stop();
                if (frames)
                    frames->stop();
                if (com_owned)
                    ::CoUninitialize();
                return 1;
            }
            std::unique_lock<std::mutex> lock(gather_mu);
            if (gathered)
                break;
            gather_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return gathered; });
        }
    }
    auto local = peer->localDescription();
    if (!local) {
        err = "WebRTC offer was not produced";
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    const std::string offer = std::string(*local);
    const bool offer_video = contains_ci(offer, "m=video") && contains_ci(offer, "H264");
    if (!offer_video) {
        err = "offer has no H.264 video m-line";
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }

    const std::string model = request.model.empty() ? "gpt-live-1.2" : request.model;
    const std::string look = request.marker
        ? std::string(k_marker_ask)
        : request.prompt;
    nlohmann::json session{
        {"model", model},
        {"instructions", request.instructions.empty()
            ? "Be concise. Describe a live video only while it is being shared. "
              "Ask the backend when the user wants files, apps, or other work done."
            : request.instructions},
        {"delegation", {{"type", request.delegation.empty() ? "client" : request.delegation}}},
        {"speech_eagerness", normalize_eagerness(request.speech_eagerness)},
    };
    const int idle_timeout_s = clamp_idle_timeout(request.idle_timeout_s);
    if (idle_timeout_s > 0) {
        session["idle_timeout_s"] = idle_timeout_s;
        session["wake_policy"] = {{"type", "speech"}};
    }
    if (!look.empty()) {
        session["input"] = nlohmann::json::array({
            {{"type", "message"}, {"role", "developer"}, {"content", nlohmann::json::array({
                {{"type", "input_text"}, {"text", look}}
            })}}
        });
    }
    if (!request.voice.empty())
        session["audio"] = {{"output", {{"voice", request.voice}}}};
    const nlohmann::json payload{{"session", session}, {"transport", {{"type", "webrtc"}, {"sdp", offer}}}};
    long http = 0;
    std::string response;
    if (startup_stop_requested() || media::cli::cancel_requested()) {
        err = "stopped during startup";
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    if (!post_session(live_url(request.base_url), request.api_key, payload.dump(), http, response, err)) {
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    nlohmann::json created;
    try {
        created = nlohmann::json::parse(response);
    } catch (...) {
        err = "session response was not JSON (HTTP " + std::to_string(http) + ")";
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    if (http < 200 || http >= 300) {
        err = "POST /v1/live/sessions HTTP " + std::to_string(http) + " " + response.substr(0, 400);
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    const std::string answer = created.value("transport", nlohmann::json::object()).value("sdp", std::string{});
    session_id = created.value("session", nlohmann::json::object()).value("id", session_id);
    const bool answer_video = answer_has_video(answer);
    if (answer.empty()) {
        err = "session response had no SDP answer";
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    peer->setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
    std::cout << "llm agent --live\n"
              << "  model        : " << model << "\n"
              << "  session      : " << (session_id.empty() ? "(waiting)" : session_id) << "\n"
              << "  audio        : " << audio_kind << " " << audio_label << "\n"
              << "  speaker      : " << (speaker_name.empty() ? "(off)" : speaker_name) << "\n"
              << "  video        : " << (video_on ? "on" : "off") << "\n"
              << "  source       : " << source_desc << "\n"
              << "  offer_video  : " << (offer_video ? "yes" : "no") << "\n"
              << "  answer_video : " << (answer_video ? "yes" : "no") << "\n"
              << "  eagerness    : " << normalize_eagerness(request.speech_eagerness) << "\n"
              << "  idle         : " << (idle_timeout_s > 0 ? std::to_string(idle_timeout_s) + "s" : "off") << "\n"
              << std::flush;

    auto publish = [&](const std::string& video_state) {
        write_json(status_path(), {
            {"active", true},
            {"state", session_started.load() ? "connected" : "connecting"},
            {"pid", static_cast<unsigned long>(::GetCurrentProcessId())},
            {"call_id", call_id},
            {"model", model},
            {"session", session_id},
            {"video", video_state},
            {"tab_generation", tab_share_generation()},
            {"muted", mic_muted.load()},
            {"device", source_desc},
            {"audio", audio_kind},
            {"offer_video", offer_video},
            {"answer_video", answer_video},
            {"saw_marker", saw_marker.load()},
            {"usage_seconds", usage_seconds.load()},
        });
    };
    publish(video_on ? "on" : "off");

    pm::audio::opus_stream::Encoder opus;
    if (!opus.open(48000, 2, pm::audio::opus_stream::k_stereo_bitrate)) {
        err = opus.fault().empty() ? "opus encoder failed" : opus.fault();
        audio.stop();
        if (frames)
            frames->stop();
        if (com_owned)
            ::CoUninitialize();
        return 1;
    }
    const int opus_frames = opus.frame_samples();
    std::vector<std::int16_t> pcm;
    std::vector<std::int16_t> chunk(static_cast<size_t>(opus_frames) * 2);
    std::uint32_t audio_ticks = 0;
    bool announced_marker = false;

    H264Encoder encoder;
    Nv12Scratch scratch;
    int enc_w = 0;
    int enc_h = 0;
    int frames_sent = 0;
    bool prompted = false;
    const auto clock0 = std::chrono::steady_clock::now();
    const auto deadline = request.seconds > 0
        ? clock0 + std::chrono::seconds(request.seconds)
        : std::chrono::steady_clock::time_point::max();

    {
        std::optional<std::string> pending_mute;
        std::optional<std::string> pending_video;
        std::string pending_input;
        {
            std::lock_guard lock(g_pending.mu);
            pending_mute = g_pending.mute;
            pending_video = g_pending.video;
            pending_input = g_pending.video_input;
            g_pending.mute.reset();
            g_pending.video.reset();
            g_pending.video_input.clear();
        }
        if (pending_mute && (*pending_mute == "on" || *pending_mute == "off")) {
            mic_muted.store(*pending_mute == "on");
            mute_dirty.store(true);
        }
        if (pending_video && *pending_video == "off") {
            video_on = false;
            sharing.store(false);
            std::string why;
            attach_source("", why);
        } else if (pending_video && *pending_video == "on") {
            const std::string next = pending_input.empty() ? video_input : pending_input;
            std::string why;
            if (!next.empty() && attach_source(next, why)) {
                video_input = next;
                video_on = true;
            }
        }
        if (brain)
            brain->set_share(video_on ? video_input : std::string{}, video_on);
    }

    bool published_connected = false;
    while (!stop.load() && !remote_closed.load() && !g_local_stop.load()) {
        if (media::cli::cancel_requested() || g_local_stop.load())
            break;
        if (request.seconds > 0 && std::chrono::steady_clock::now() >= deadline)
            break;
        if (session_started.load() && !published_connected) {
            published_connected = true;
            publish(video_on ? "on" : "off");
        }
        for (const auto& cmd : claim_commands()) {
            if (cmd.value("cmd", std::string{}) == "stop") {
                stop.store(true);
                g_local_stop.store(true);
                break;
            }
            if (cmd.value("cmd", std::string{}) == "mute") {
                const std::string state = cmd.value("mute", std::string{});
                if (state == "on" || state == "off") {
                    if (state == "on")
                        std::fill(pcm.begin(), pcm.end(), std::int16_t{0});
                    mic_muted.store(state == "on");
                    mute_dirty.store(true);
                    std::cout << "\n[live] mic " << (state == "on" ? "muted" : "open") << "\n" << std::flush;
                    publish(video_on ? "on" : "off");
                }
            }
            if (cmd.value("cmd", std::string{}) == "video") {
                const std::string state = cmd.value("video", std::string{});
                if (state == "off") {
                    video_on = false;
                    sharing.store(false);
                    std::string why;
                    attach_source("", why);
                    encoder.close();
                    enc_w = 0;
                    std::cout << "\n[live] video off\n" << std::flush;
                    share_dirty.store(true);
                } else if (state == "on") {
                    const std::string next = cmd.value("input", video_input);
                    std::string why;
                    encoder.close();
                    enc_w = 0;
                    if (!next.empty() && attach_source(next, why)) {
                        video_input = next;
                        video_on = true;
                        sharing.store(false);
                        std::cout << "\n[live] video on " << source_desc << "\n" << std::flush;
                    } else {
                        video_on = false;
                        sharing.store(false);
                        source_desc = "(off)";
                        std::cout << "\n[live] video attach failed: "
                                  << (why.empty() ? "no source" : why) << "\n" << std::flush;
                    }
                    share_dirty.store(true);
                }
                if (brain)
                    brain->set_share(video_on ? video_input : std::string{}, video_on);
                publish(video_on ? "on" : "off");
            }
        }

        if (stop.load() || remote_closed.load() || g_local_stop.load())
            break;

        if (events->isOpen() && session_started.load() && share_dirty.exchange(false))
            announce_share(sharing.load());

        if (events->isOpen() && session_started.load() && mute_dirty.exchange(false)) {
            send_live({
                {"type", mic_muted.load() ? "session.input_audio.mute" : "session.input_audio.unmute"},
            });
            logger::debug(std::string("gpt-live mic ") + (mic_muted.load() ? "mute" : "unmute"));
        }

        if (request.marker && events->isOpen() && session_started.load() && !prompted) {
            prompted = true;
            send_live({
                {"type", "session.instructions.append"},
                {"event_id", "tanit-look"},
                {"delegation_id", nullptr},
                {"content", k_marker_ask},
            });
        }

        int got = audio.pull(chunk.data(), opus_frames, 5);
        if (got > 0 && audio_track->isOpen()) {
            if (mic_muted.load())
                std::fill(chunk.begin(), chunk.begin() + static_cast<size_t>(got) * 2, static_cast<std::int16_t>(0));
            pcm.insert(pcm.end(), chunk.begin(), chunk.begin() + static_cast<size_t>(got) * 2);
            while (static_cast<int>(pcm.size()) >= opus_frames * 2) {
                auto packet = opus.encode(pcm.data(), static_cast<size_t>(opus_frames) * 2);
                pcm.erase(pcm.begin(), pcm.begin() + static_cast<size_t>(opus_frames) * 2);
                if (packet.empty())
                    continue;
                audio_rtp->timestamp = audio_rtp->startTimestamp + audio_ticks;
                audio_ticks += static_cast<std::uint32_t>(opus_frames);
                rtc::binary bin(packet.size());
                memcpy(bin.data(), packet.data(), packet.size());
                try {
                    audio_track->send(bin);
                } catch (const std::exception& ex) {
                    logger::warn(std::string("gpt-live audio send: ") + ex.what());
                }
            }
        }

        pm::video::VideoFrame copy;
        bool fresh = false;
        std::uint64_t sent_gen = 0;
        std::chrono::steady_clock::time_point captured{};
        {
            std::lock_guard<std::mutex> lock(latest.mu);
            if (latest.fresh && video_on && latest.generation == video_gen.load(std::memory_order_relaxed)) {
                copy = latest.frame;
                sent_gen = latest.generation;
                captured = latest.captured;
                latest.fresh = false;
                fresh = true;
            } else if (latest.fresh) {
                latest.fresh = false;
            }
        }
        if (fresh && sent_gen == video_gen.load(std::memory_order_acquire) && video_track->isOpen()
            && (copy.format == pm::video::PixelFormat::BGR24 || copy.format == pm::video::PixelFormat::RGB24)
            && copy.width > 1 && copy.height > 1) {
            int w = 0, h = 0;
            fit_size(copy.width, copy.height, w, h);
            if (enc_w != w || enc_h != h) {
                std::string enc_err;
                if (!encoder.open(w, h, k_fps, enc_err)) {
                    std::cout << "\n[live] encoder: " << enc_err << "\n" << std::flush;
                    enc_w = 0;
                } else {
                    enc_w = w;
                    enc_h = h;
                }
            }
            if (enc_w == w && sent_gen == video_gen.load(std::memory_order_acquire)) {
                const int stride = copy.stride > 0 ? copy.stride : 0;
                std::vector<std::uint8_t> nal;
                std::string enc_err;
                const bool key = frames_sent == 0 || (frames_sent % (k_fps * 2)) == 0;
                const bool valid = scratch.convert(
                    copy.data.data(), copy.data.size(), stride,
                    copy.width, copy.height, copy.format == pm::video::PixelFormat::RGB24,
                    w, h);
                if (!valid) {
                    logger::warn("gpt-live video frame has an invalid layout");
                } else if (encoder.encode(scratch.pixels, key, nal, enc_err) && !nal.empty()
                           && sent_gen == video_gen.load(std::memory_order_acquire)) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(captured - clock0).count();
                    const auto ticks = ms > 0 ? static_cast<std::uint64_t>(ms) * 90ull : 0ull;
                    video_rtp->timestamp = video_rtp->startTimestamp + static_cast<std::uint32_t>(ticks);
                    rtc::binary bin(nal.size());
                    memcpy(bin.data(), nal.data(), nal.size());
                    try {
                        video_track->send(bin);
                        ++frames_sent;
                        if (!sharing.load()) {
                            sharing.store(true);
                            share_dirty.store(true);
                        }
                    } catch (const std::exception& ex) {
                        logger::warn(std::string("gpt-live video send: ") + ex.what());
                    }
                } else if (!enc_err.empty()) {
                    logger::warn("gpt-live encoder: " + enc_err);
                    encoder.close();
                    enc_w = 0;
                }
            }
        }
        if (saw_marker.load() && !announced_marker) {
            announced_marker = true;
            std::cout << "\n[live] marker matched\n" << std::flush;
        }
        const auto now_ms = live_now_ms();
        const auto user_due = user_finish_due_ms.load();
        if (user_due > 0 && now_ms >= user_due) {
            finish_user_turn();
        } else {
            bool user_open = false;
            {
                std::lock_guard<std::mutex> lock(transcript_mu);
                user_open = !user_turn.empty();
            }
            const auto last_user = user_delta_ms.load();
            if (user_open && last_user > 0 && now_ms - last_user >= 900)
                finish_user_turn();
        }
        bool asst_open = false;
        {
            std::lock_guard<std::mutex> lock(transcript_mu);
            asst_open = assistant_open;
        }
        const auto last_asst = asst_delta_ms.load();
        if (asst_open && last_asst > 0 && now_ms - last_asst >= 1200)
            finish_assistant_turn();
        ::Sleep(5);
    }
    finish_user_turn();
    finish_assistant_turn();

    {
        std::lock_guard lock(brain_mu);
        if (brain) {
            brain->stop();
            brain.reset();
        }
        bind_live_brain({});
    }
    retire_video();
    audio.stop();
    speaker->stop();
    if (frames)
        frames->stop();
    marker.stop();
    encoder.close();
    if (!remote_closed.load() && events->isOpen())
        send_live({{"type", "session.close"}});
    if (events->isOpen()) {
        const auto close_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!remote_closed.load() && std::chrono::steady_clock::now() < close_deadline)
            ::Sleep(20);
    }
    events->onMessage(nullptr, nullptr);
    if (!remote_closed.load())
        std::cout << "\n[live] session.closed not observed; usage unconfirmed\n" << std::flush;
    publish("closed");
    write_json(status_path(), {
        {"active", false},
        {"state", remote_closed.load() ? "closed" : "failed"},
        {"pid", 0},
        {"call_id", call_id},
        {"saw_marker", saw_marker.load()},
        {"session", session_id},
        {"usage_seconds", usage_seconds.load()},
        {"finalization_confirmed", remote_closed.load()},
        {"reason", closed_reason},
    });
    {
        std::lock_guard lock(g_call_mu);
        if (g_call_id == call_id)
            g_call_id.clear();
    }
    g_local_stop.store(false);
    release_live_lock();
    peer->close();
    if (com_owned)
        ::CoUninitialize();
    std::cout << "\nllm agent --live: stopped"
              << (frames_sent ? " frames=" + std::to_string(frames_sent) : "")
              << (played->load() ? " played=" + std::to_string(played->load()) : "")
              << (usage_seconds.load() >= 0 ? " usage.seconds=" + std::to_string(usage_seconds.load()) : "")
              << "\n" << std::flush;
    if (request.marker && !saw_marker.load()) {
        err = "marker was not read";
        return 1;
    }
    return 0;
}

} // namespace media::llm::gpt_live

#else

namespace media::llm::gpt_live {
std::filesystem::path runtime_dir()
{
    return {};
}
std::filesystem::path status_path()
{
    return {};
}
std::filesystem::path command_path()
{
    return {};
}
int begin_call(std::string&, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
void abandon_call(const std::string&)
{
}
int run(const Request&, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int request_video(const std::string&, const std::string&, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int request_mute(const std::string&, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int request_stop(std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int request_cancel_brain()
{
    return 0;
}
int print_status(bool, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int push_tab_frame(const std::uint8_t*, std::size_t, std::string& err)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
int push_tab_frame(const std::uint8_t*, std::size_t, std::string& err,
                   const std::string&, std::uint64_t, std::uint64_t)
{
    err = "GPT-Live requires FEATURE_GPT_LIVE on Windows";
    return 1;
}
std::uint64_t tab_share_generation()
{
    return 0;
}
std::string active_call_id()
{
    return {};
}
} // namespace media::llm::gpt_live

#endif
