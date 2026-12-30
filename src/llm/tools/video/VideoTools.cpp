// Copyright PolyMech / pm-image. Internal use only.
#include "llm/tools/video/VideoTools.hpp"

#include "core/cli_cancel.hpp"
#include "core/settings_runtime.hpp"
#include "core/transform.hpp"
#include "json/json_utils.hpp"
#include "llm/llm_image_tool_defaults.hpp"
#include "core/pixlwiz_provider_models_cli.hpp"
#include "string/string_utils.hpp"

#include <string>
#include <vector>

namespace media::llm::path::detail {

namespace {

int json_int_or(const nlohmann::json& args, const char* key, int fallback) {
    if (args.is_object() && args.contains(key) && args[key].is_string()) {
        try {
            return std::stoi(args[key].get<std::string>());
        } catch (...) {
            return fallback;
        }
    }
    return static_cast<int>(media::json::int_or(args, key, fallback));
}

std::string json_text_or(const nlohmann::json& args, const char* key, const std::string& fallback = {}) {
    const std::string value = media::json::text_or(args, key);
    return value.empty() ? fallback : value;
}

std::vector<std::string> json_path_list(const nlohmann::json& args, const char* key) {
    const std::string one = media::json::text_or(args, key);
    if (!one.empty())
        return {one};
    std::vector<std::string> out = get_string_array(args, key);
    std::erase_if(out, [](const std::string& s) { return s.empty(); });
    return out;
}

void resolve_path_list(std::vector<std::string>& paths) {
    for (std::string& p : paths)
        p = resolve_tool_path_string(p);
}

std::string keyframe_path_key(std::string p) {
    p = resolve_tool_path_string(std::move(p));
    for (char& c : p) {
        if (c == '\\')
            c = '/';
    }
    return media::strutil::lower_ascii(std::move(p));
}

bool keyframes_agree(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty())
        return true;
    return keyframe_path_key(a) == keyframe_path_key(b);
}

} // namespace

ExecuteResult do_create_video(const nlohmann::json& args, const std::string& tool) {
    const std::string pfx = tool + ": ";

    media::TransformOptions opt;
    media::apply_transform_options_from_json(nlohmann::json::object(), opt);
    opt.provider.clear();
    opt.model.clear();
    opt.api_key.clear();
    opt.base_url.clear();
    nlohmann::json defaults_src = nlohmann::json::object();
    apply_chat_video_defaults_for_tool_options(opt.provider, opt.model, defaults_src);
    media::runtime_settings::merge_provider_credentials(
        opt.provider, false, opt.api_key, opt.base_url);
    ensure_api_key_for_image_provider(opt.provider, opt.api_key);
    ensure_base_url_for_image_provider(opt.provider, opt.base_url);
    if (opt.provider.empty() || opt.model.empty()) {
        return fatal(pfx + "no provider/model configured: set Chat -> Video provider/model in Settings");
    }

    const std::string provider_lc = opt.provider;
    if (provider_lc != "tanit" && provider_lc != "openrouter") {
        return fatal(pfx + "unsupported video provider `" + provider_lc
                     + "`: set Chat -> Video to Tanit or OpenRouter");
    }

    std::string prompt = media::json::text_or(args, "prompt");
    if (prompt.empty())
        return fatal(pfx + "`prompt` must be a non-empty string");
    opt.prompt = prompt;

    std::string out_path;
    if (args.contains("output") && args["output"].is_string()) {
        const std::string raw = args["output"].get<std::string>();
        if (!raw.empty())
            out_path = resolve_tool_path_string(raw);
    }
    out_path = media::place_generated_video(out_path, opt.prompt);
    if (const std::string wOut = llm_path_fs_deny(out_path); !out_path.empty() && !wOut.empty()) {
        PerFileResult r;
        r.path = out_path;
        r.ok = false;
        r.error = wOut;
        std::vector<PerFileResult> one;
        one.push_back(std::move(r));
        return build_envelope(tool, std::move(one));
    }
    if (const std::string wW = llm_path_write_deny(out_path); !out_path.empty() && !wW.empty()) {
        PerFileResult r;
        r.path = out_path;
        r.ok = false;
        r.error = wW;
        std::vector<PerFileResult> one;
        one.push_back(std::move(r));
        return build_envelope(tool, std::move(one));
    }

    media::cli::yield_to_interrupt();
    if (media::cli::cancel_requested())
        return fatal(pfx + "interrupted (Ctrl+C)");

    opt.video_first_frame = json_text_or(args, "start_frame", media::json::text_or(args, "image"));
    opt.video_last_frame = json_text_or(args, "last_frame", media::json::text_or(args, "lastFrame"));
    {
        std::vector<std::string> src = json_path_list(args, "src");
        if (src.empty())
            src = json_path_list(args, "paths");
        if (src.size() > 2)
            return fatal(pfx + "at most two `src` stills (first frame, last frame); extra style images use `references`");
        if (!src.empty()) {
            const std::string src0 = src[0];
            const std::string src1 = src.size() > 1 ? src[1] : std::string{};
            // Video workflow pins start/end and the host merges them; models often also pass src.
            if (!opt.video_first_frame.empty() && !keyframes_agree(opt.video_first_frame, src0))
                return fatal(pfx + "start_frame and src[0] disagree");
            if (!src1.empty() && !opt.video_last_frame.empty() && !keyframes_agree(opt.video_last_frame, src1))
                return fatal(pfx + "last_frame and src[1] disagree");
            if (opt.video_first_frame.empty())
                opt.video_first_frame = src0;
            if (opt.video_last_frame.empty() && !src1.empty())
                opt.video_last_frame = src1;
        }
    }
    if (!opt.video_first_frame.empty())
        opt.video_first_frame = resolve_tool_path_string(opt.video_first_frame);
    if (!opt.video_last_frame.empty())
        opt.video_last_frame = resolve_tool_path_string(opt.video_last_frame);
    {
        std::vector<std::string> refs = json_path_list(args, "reference_images");
        if (refs.empty())
            refs = json_path_list(args, "references");
        if (refs.empty())
            refs = json_path_list(args, "reference");
        resolve_path_list(refs);
        opt.reference_images = std::move(refs);
    }

    // Veo accepts JPEG or PNG only. A picked still is often HEIC or WebP
    // stored under a .jpg name. Decode and cap the long edge before upload.
    // load_image_for_transform already does that when these flags are set.
    opt.resize_first = true;
    opt.preresize_raw_only = false;
    {
        const std::string frame_res = media::json::text_or(args, "resolution");
        if (frame_res == "1080p")
            opt.resize_width = 1920;
        else if (frame_res == "4K" || frame_res == "2160p")
            opt.resize_width = 3840;
        else
            opt.resize_width = 1280;
    }

    opt.video_duration = json_int_or(args, "duration", json_int_or(args, "seconds", 0));
    opt.video_resolution = media::json::text_or(args, "resolution");
    opt.aspect_ratio = json_text_or(args, "aspect_ratio", media::json::text_or(args, "aspectRatio"));
    opt.video_generate_audio = media::json::flag_or(args, "generate_audio", false);

    nlohmann::json extra = nlohmann::json::object();
    static const char* kPassthrough[] = {
        "personGeneration", "negativePrompt", "enhancePrompt", "conditioningScale",
    };
    for (const char* k : kPassthrough) {
        if (args.contains(k) && !args[k].is_null())
            extra[k] = args[k];
    }
    if (!extra.empty())
        opt.provider_options = std::move(extra);

    const std::string intended_path = out_path.empty()
        ? media::default_video_output_path(opt.prompt)
        : out_path;
    nlohmann::json meta = nlohmann::json::object();
    meta["intended_output_path"] = intended_path;
    meta["note"] = provider_lc == "openrouter"
        ? "OpenRouter video via POST /v1/videos. On success `output_path` is authoritative."
        : "Tanit video via LiteLLM POST /v1/videos. On success `output_path` is authoritative.";

    const media::TransformResult tr = media::create_video(out_path, opt, nullptr, nullptr);
    std::vector<PerFileResult> out;
    PerFileResult r;
    r.path = intended_path;
    if (tr.ok) {
        r.ok = true;
        r.output_path = tr.output_path.empty() ? intended_path : tr.output_path;
        r.path = r.output_path;
        meta["output_path"] = r.output_path;
        if (!tr.ai_text.empty())
            meta["job_id"] = tr.ai_text;
        r.result = std::move(meta);
    } else {
        r.error = tr.error;
        r.result = std::move(meta);
    }
    out.push_back(std::move(r));
    return build_envelope(tool, std::move(out));
}

// ── Catalog schema ────────────────────────────────────────────────────────

namespace {

nlohmann::json create_video_fallback_input_schema() {
    nlohmann::json props = nlohmann::json::object();
    props["prompt"] = {
        {"type", "string"},
        {"description", "Motion / camera / lighting; combine with the user\u2019s wording and context."},
    };
    props["duration"] = {
        {"type", "integer"},
        {"enum", nlohmann::json::array({4, 6, 8})},
        {"description", "Clip length in seconds. Veo accepts 4 / 6 / 8 only."},
    };
    props["resolution"] = {
        {"type", "string"},
        {"enum", nlohmann::json::array({"720p", "1080p", "4K"})},
    };
    props["aspect_ratio"] = {
        {"type", "string"},
        {"enum", nlohmann::json::array({"16:9", "9:16"})},
    };
    props["generate_audio"] = {{"type", "boolean"}};
    props["src"] = {
        {"type", "array"},
        {"items", {{"type", "string"}}},
        {"minItems", 1},
        {"maxItems", 2},
        {"description", "Keyframe stills (host paths). [0] is the first frame, [1] is the last. "
                        "Same as start_frame/last_frame; if both are sent they must match. "
                        "Extra style images go in references."},
    };
    props["paths"] = {
        {"type", "array"},
        {"items", {{"type", "string"}}},
        {"minItems", 1},
        {"maxItems", 2},
        {"description", "Alias of src. When the user does not name a path, use the selected files already listed in this turn."},
    };
    props["start_frame"] = {
        {"type", "string"},
        {"description",
         "Optional start-frame still (host path). Alias of a single src[0]. "
         "When the user animates a prior picture, use the exact path from ## Session Items "
         "or Selected files; omit for plain text-to-video."},
    };
    props["image"] = {
        {"type", "string"},
        {"description", "Legacy alias of start_frame."},
    };
    props["last_frame"] = {
        {"type", "string"},
        {"description",
         "Optional last-frame still (host path). Alias of src[1]. "
         "Use a second Session Items / selection still only when the user wants a distinct end frame."},
    };
    props["reference_images"] = {
        {"type", "array"},
        {"items", {{"type", "string"}}},
        {"description", "Style / brand reference images (not keyframes). Sent as OpenRouter input_references."},
    };
    props["references"] = {
        {"type", "array"},
        {"items", {{"type", "string"}}},
        {"description", "Alias of reference_images."},
    };
    props["reference"] = {
        {"type", "string"},
        {"description", "Single-path alias of reference_images."},
    };
    props["output"] = {
        {"type", "string"},
        {"description", "Optional output path."},
    };
    return nlohmann::json{
        {"type", "object"},
        {"properties", std::move(props)},
        {"required", nlohmann::json::array({"prompt"})},
        {"additionalProperties", false},
    };
}

} // namespace

ToolDef make_create_video() {
    return ToolDef{
        "create_video",
        "Generate a short video clip. **Infer** arguments once from the user prompt, ## Session Items, "
        "the runtime folder/selection block, and this tool\u2019s parameter schema. "
        "Plain text-to-video: `prompt` only (omit frames). Image-to-video: keyframes via **start_frame** / "
        "**last_frame** (or **src** / **paths** `[0]`/`[1]`; aliases may both be sent if they match) — "
        "prefer exact paths from Session Items or Selected files; do not invent paths. "
        "Style / brand stills use **references** (or **reference_images** / **reference**); they are "
        "not keyframes. When the host Filmstrip inject already pins start/end, do not also pass src/paths. "
        "**Single-call rule: at most one `create_video` per user request.** Never auto-retry after a failure. "
        "Tanit aliases (`video-fast`, `video-deep`) use LiteLLM `/v1/videos` (OpenRouter Veo). "
        "The reply carries "
        "`results[0].result.intended_output_path` (and `output_path` when `ok`). "
        "Always use the successful `output_path` as authoritative. On Android, Tanit keeps that "
        "tool-readable file and Settings \u2192 Save to device controls the additional Movies copy.",
        create_video_fallback_input_schema(),
    };
}

void enrich_create_video_schema(std::vector<ToolDef>& tools) {
    for (ToolDef& t : tools) {
        if (t.name != "create_video")
            continue;
        std::string provider;
        std::string model;
        nlohmann::json empty_opts = nlohmann::json::object();
        media::llm::apply_chat_video_defaults_for_tool_options(provider, model, empty_opts);
        provider = media::strutil::lower_ascii(provider);
        if (provider.empty() || model.empty())
            return;

        if (provider == "tanit" && media::pixlwiz_cli::is_tanit_video_model(model)) {
            t.input_schema = media::pixlwiz_cli::tanit_video_tool_parameters(model);
            t.description += "\n\nCurrent Chat \u2192 Video model: `" + model
                + "` (Tanit / LiteLLM `/v1/videos`). Durations are 4 / 6 / 8 only.";
            return;
        }
        if (provider == "openrouter") {
            t.input_schema = create_video_fallback_input_schema();
            t.description += "\n\nCurrent Chat \u2192 Video model: `" + model
                + "` (OpenRouter `/v1/videos`). Image-to-video models need a start frame.";
            return;
        }
        return;
    }
}

} // namespace media::llm::path::detail
