// Portable HTTP `--consent-ui stream` ask surface. Desktop InquireTools.cpp
// and the Android phone listener both compile this file. FTXUI stays in
// InquireTools.cpp.

#include "llm/tools/inquire/InquireTools.hpp"

#include "json/json_utils.hpp"
#include "logging/logger.h"
#include "process/cli_cancel.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pm::llm::inquire {

const char* to_string(Kind k) noexcept
{
    switch (k) {
        case Kind::Text:        return "text";
        case Kind::Choice:      return "choice";
        case Kind::MultiChoice: return "multi_choice";
        case Kind::Confirm:     return "confirm";
    }
    return "text";
}

Kind parse_kind(std::string_view s, Kind fallback) noexcept
{
    if (s == "text")         return Kind::Text;
    if (s == "choice")       return Kind::Choice;
    if (s == "multi_choice") return Kind::MultiChoice;
    if (s == "confirm")      return Kind::Confirm;
    return fallback;
}

const char* to_string(StoppedBy s) noexcept
{
    switch (s) {
        case StoppedBy::Submitted:        return "submitted";
        case StoppedBy::DefaultedOnEmpty: return "default";
        case StoppedBy::Cancelled:        return "cancelled";
        case StoppedBy::Timeout:          return "timeout";
        case StoppedBy::Scripted:         return "scripted";
        case StoppedBy::Error:            return "error";
    }
    return "error";
}

std::string stopped_by_label(StoppedBy s) { return to_string(s); }

namespace {

struct StreamAskSlot {
    std::promise<nlohmann::json> promise;
    std::atomic<bool> done{false};

    void finish(nlohmann::json reply)
    {
        bool expected = false;
        if (done.compare_exchange_strong(expected, true))
            promise.set_value(std::move(reply));
    }
};

struct StreamAskEmitFrame {
    std::uint64_t ticket = 0;
    StreamAskEmit fn;
};

struct StreamAskState {
    std::mutex mu;
    std::uint64_t next_ticket = 0;
    std::vector<StreamAskEmitFrame> stack;
    StreamAskEmit emit;
    std::unordered_map<std::string, std::shared_ptr<StreamAskSlot>> pending;
    std::atomic<bool> backend_installed{false};
};

StreamAskState& stream_ask_state()
{
    static StreamAskState state;
    return state;
}

void publish_top_ask_emit(StreamAskState& state)
{
    state.emit = state.stack.empty() ? StreamAskEmit{} : state.stack.back().fn;
}

std::string make_stream_ask_req_id()
{
    using namespace std::chrono;
    static std::atomic<std::uint64_t> counter{0};
    const auto now = static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    const auto n = counter.fetch_add(1, std::memory_order_relaxed);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "ask-%llu-%llu",
                  static_cast<unsigned long long>(now),
                  static_cast<unsigned long long>(n));
    return std::string(buf);
}

nlohmann::json question_to_stream_json(const std::string& req_id, const Question& q)
{
    nlohmann::json j;
    j["reqId"] = req_id;
    j["kind"] = to_string(q.kind);
    j["question"] = q.question;
    j["options"] = q.options;
    j["placeholder"] = q.placeholder;
    j["multiline"] = q.multiline;
    j["timeoutMs"] = q.timeout_ms;
    if (q.default_text)
        j["defaultText"] = *q.default_text;
    if (q.default_index)
        j["defaultIndex"] = *q.default_index;
    if (!q.default_indices.empty())
        j["defaultIndices"] = q.default_indices;
    if (q.default_bool)
        j["defaultBool"] = *q.default_bool;
    return j;
}

Answer answer_from_stream_reply(const Question& q, const nlohmann::json& j, long long elapsed_ms)
{
    Answer a;
    a.elapsed_ms = elapsed_ms;

    const std::string stopped = j.value("stoppedBy", std::string{"submitted"});
    if (stopped == "submitted") {
        a.ok = true;
        a.stopped_by = StoppedBy::Submitted;
    } else if (stopped == "default") {
        a.ok = true;
        a.stopped_by = StoppedBy::DefaultedOnEmpty;
    } else if (stopped == "cancelled") {
        a.ok = false;
        a.stopped_by = StoppedBy::Cancelled;
    } else if (stopped == "timeout") {
        a.ok = false;
        a.stopped_by = StoppedBy::Timeout;
    } else if (stopped == "error") {
        a.ok = false;
        a.stopped_by = StoppedBy::Error;
        a.error = j.value("error", std::string{"ask_user: stream ui error"});
    } else {
        a.ok = true;
        a.stopped_by = StoppedBy::Submitted;
    }

    if (!a.ok && a.stopped_by != StoppedBy::Error)
        a.error = j.value("error", std::string{});

    switch (q.kind) {
        case Kind::Text:
            if (j.contains("text") && j["text"].is_string())
                a.text = j["text"].get<std::string>();
            else if (a.stopped_by == StoppedBy::DefaultedOnEmpty && q.default_text)
                a.text = *q.default_text;
            break;
        case Kind::Choice:
            if (j.contains("index") && j["index"].is_number_integer())
                a.index = j["index"].get<int>();
            break;
        case Kind::MultiChoice:
            if (j.contains("indices") && j["indices"].is_array()) {
                for (const auto& v : j["indices"])
                    if (v.is_number_integer())
                        a.indices.push_back(v.get<int>());
            }
            break;
        case Kind::Confirm:
            if (j.contains("bool") && j["bool"].is_boolean())
                a.flag = j["bool"].get<bool>();
            break;
    }
    return a;
}

} // namespace

bool stream_ask_bound() noexcept
{
    std::lock_guard<std::mutex> lk(stream_ask_state().mu);
    return static_cast<bool>(stream_ask_state().emit);
}

Answer ask_via_stream(const Question& q)
{
    const auto t0 = std::chrono::steady_clock::now();
    StreamAskEmit emit;
    {
        std::lock_guard<std::mutex> lk(stream_ask_state().mu);
        emit = stream_ask_state().emit;
    }
    if (!emit) {
#if defined(__ANDROID__)
        Answer a;
        a.ok = false;
        a.stopped_by = StoppedBy::Error;
        a.error = "ask_user: no stream client";
        return a;
#else
        return ask_cli(q);
#endif
    }

    const std::string req_id = make_stream_ask_req_id();
    auto slot = std::make_shared<StreamAskSlot>();
    auto future = slot->promise.get_future();
    {
        std::lock_guard<std::mutex> lk(stream_ask_state().mu);
        stream_ask_state().pending[req_id] = slot;
    }

    const std::string payload = question_to_stream_json(req_id, q).dump();
    if (!emit("ask", payload)) {
        slot->finish(nlohmann::json{
            {"reqId", req_id},
            {"stoppedBy", "error"},
            {"error", "ask_user: stream emit failed"},
        });
    }

    nlohmann::json reply{
        {"reqId", req_id},
        {"stoppedBy", "cancelled"},
        {"error", "ask_user: stream ask cancelled"},
    };
    for (;;) {
        if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready)
            break;
        if (media::cli::cancel_requested() || media::cli::turn_deadline_reached()
            || !media::cli::turn_client_connected()) {
            const bool timed_out = media::cli::turn_deadline_reached();
            slot->finish(nlohmann::json{
                {"reqId", req_id},
                {"stoppedBy", "cancelled"},
                {"error", timed_out ? "ask_user: timed out" : "ask_user: cancelled"},
            });
            break;
        }
    }
    try {
        reply = future.get();
    } catch (...) {
        /* keep cancelled default */
    }
    {
        std::lock_guard<std::mutex> lk(stream_ask_state().mu);
        stream_ask_state().pending.erase(req_id);
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    return answer_from_stream_reply(q, reply, elapsed);
}

std::uint64_t bind_stream_ask_emit(StreamAskEmit emit)
{
    std::lock_guard<std::mutex> lk(stream_ask_state().mu);
    auto& state = stream_ask_state();
    const std::uint64_t ticket = ++state.next_ticket;
    state.stack.push_back(StreamAskEmitFrame{ticket, std::move(emit)});
    publish_top_ask_emit(state);
    return ticket;
}

void restore_stream_ask_emit(std::uint64_t ticket)
{
    if (ticket == 0)
        return;
    std::lock_guard<std::mutex> lk(stream_ask_state().mu);
    auto& state = stream_ask_state();
    for (auto it = state.stack.begin(); it != state.stack.end(); ++it) {
        if (it->ticket != ticket)
            continue;
        state.stack.erase(it);
        publish_top_ask_emit(state);
        return;
    }
}

bool resolve_stream_ask(const std::string& reply_json)
{
    nlohmann::json reply = media::json::try_parse(reply_json);
    if (!reply.is_object())
        return false;
    const std::string req_id = reply.value("reqId", std::string{});
    if (req_id.empty())
        return false;
    std::shared_ptr<StreamAskSlot> slot;
    {
        std::lock_guard<std::mutex> lk(stream_ask_state().mu);
        const auto it = stream_ask_state().pending.find(req_id);
        if (it == stream_ask_state().pending.end())
            return false;
        slot = it->second;
    }
    slot->finish(std::move(reply));
    return true;
}

void cancel_stream_ask()
{
    std::unordered_map<std::string, std::shared_ptr<StreamAskSlot>> pending;
    {
        std::lock_guard<std::mutex> lk(stream_ask_state().mu);
        pending.swap(stream_ask_state().pending);
    }
    for (auto& [req_id, slot] : pending) {
        if (!slot)
            continue;
        slot->finish(nlohmann::json{
            {"reqId", req_id},
            {"stoppedBy", "cancelled"},
            {"error", "ask_user: stream ask cancelled"},
        });
    }
}

void ensure_stream_ask_ui_backend()
{
#if defined(__ANDROID__)
    return;
#else
    auto& state = stream_ask_state();
    bool expected = false;
    if (!state.backend_installed.compare_exchange_strong(expected, true))
        return;
    set_ui_backend([](const Question& q) -> Answer { return ask_via_stream(q); });
    logger::info("[ask_user] stream UI backend installed (HTTP --consent-ui stream)");
#endif
}

} // namespace pm::llm::inquire
