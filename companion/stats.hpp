#pragma once
// The runtime's measurements as lines to read: a few for the page they belong
// to, and all of them for Diagnostics.
#include "../shared/cheeky_gaze_abi.h"
#include "../shared/fg_methods.hpp"
#include "json.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace cheeky::companion {
struct Stat { std::string label, value; };
struct StatGroup { std::string title, note; std::vector<Stat> stats; };

namespace stats {
using Json = std::string_view;
template<class... Values> std::string print(const char* pattern, Values... values) {
    char text[256]{};
    _snprintf_s(text, sizeof(text), _TRUNCATE, pattern, values...);
    return text;
}
inline constexpr char unknown[] = "--";
inline double number(Json object, const char* key) { return parse_number(json_member(object, key)); }
inline bool flag(Json object, const char* key) { return number(object, key) != 0; } // true or 1.
inline bool has_text(Json object, const char* key) { return !json_text(json_member(object, key)).empty(); }
// Text, numbers and yes or no, as the runtime wrote them.
inline std::string plain(Json object, const char* key) {
    const auto raw = json_member(object, key);
    if (raw == "true") return "Yes";
    if (raw == "false") return "No";
    if (raw.empty() || raw == "null" || raw == "\"\"") return unknown;
    return raw.front() == '"' ? json_text(raw) : std::string(raw);
}
inline std::string ms(double value) { return value > 0 ? print("%.2f ms", value) : unknown; }
inline std::string ms(Json object, const char* key) { return ms(number(object, key)); }
inline std::string count(Json object, const char* key) { return json_member(object, key).empty() ? unknown : print("%.0f", number(object, key)); }
inline std::string size(double width, double height) { return width > 0 && height > 0 ? print("%.0f x %.0f", width, height) : unknown; }
inline std::string size(Json object, const char* width, const char* height) { return size(number(object, width), number(object, height)); }
inline std::string gigabytes(double bytes) { return print("%.1f GB", bytes / 1073741824); }
// The part of a whole image that a region takes up, and where it starts.
inline std::string region(Json part, const char* width, const char* height, const char* x, const char* y, double whole_width, double whole_height) {
    const double w = number(part, width), h = number(part, height);
    if (w <= 0 || h <= 0 || whole_width <= 0 || whole_height <= 0) return size(w, h);
    return size(w, h) + print(" (%.0f%%)\nat %.0f, %.0f", 100 * w * h / (whole_width * whole_height), number(part, x), number(part, y));
}
inline std::string saved(double full, double foveated) {
    return full > 0 && foveated > 0 ? print("%.2f ms (%.0f%%)", full - foveated, 100 * (full - foveated) / full) : unknown;
}
// GPU time per game frame, as in the performance overlay: both eyes together.
inline void add_pass(std::vector<Stat>& out, Json snapshot, std::string_view name, const char* rest) {
    for (const auto pass : json_objects(json_member(json_member(snapshot, "performance_overlay"), "passes"))) {
        const double total = number(pass, "total"), focus = number(pass, "focus"), periphery = number(pass, "periphery");
        if (json_text(json_member(pass, "name")) != name || total <= 0) continue;
        out.push_back({"GPU time, both eyes", ms(total)});
        if (number(pass, "split") == 0) return;
        out.push_back({"  Focus area", ms(focus)});
        out.push_back({"  Periphery", ms(periphery)});
        if (total - focus - periphery >= .05) out.push_back({rest, ms(total - focus - periphery)});
        return;
    }
}
inline const char* alignment(double source) {
    switch (static_cast<int>(source)) {
    case 1: return "Streamline projection";
    case 2: return "OpenXR";
    case 3: return "OpenVR";
    case 4: return "LibOVR";
    default: return "Set by hand";
    }
}
inline bool quad(Json snapshot) { return flag(json_member(snapshot, "quad_views"), "active"); }

struct Group : StatGroup {
    explicit Group(std::string name, std::string text = {}) { title = std::move(name); note = std::move(text); }
    void add(std::string label, std::string value) { stats.push_back({std::move(label), std::move(value)}); }
    void text(const char* label, Json object, const char* key) { add(label, plain(object, key)); }
    void time(const char* label, Json object, const char* key) { add(label, ms(object, key)); }
    // Two or three numbers that belong together.
    void counts(const char* label, Json object, std::initializer_list<const char*> keys) {
        std::string all;
        for (const auto* key : keys) all += (all.empty() ? "" : " / ") + count(object, key);
        add(label, all);
    }
    // The average and the latest sample.
    void pair(std::string label, Json object, const std::string& average, const std::string& last, bool sampled = true) {
        const double mean = number(object, average.c_str());
        add(std::move(label), sampled && mean > 0 ? print("%.2f / %.2f ms", mean, number(object, last.c_str())) : unknown);
    }
};

inline Group state(Json s) {
    Group g("State");
    const auto game = json_member(s, "game_dlss"), fg = json_member(s, "fg"), nr = json_member(s, "nr_details");
    std::string apis;
    for (const auto& [key, name] : {std::pair{"d3d11", "DX11"}, {"d3d12", "DX12"}, {"vulkan", "Vulkan"}})
        if (flag(game, key)) apis += (apis.empty() ? "" : ", ") + std::string(name);
    const auto found = json_text(json_member(game, "state"));
    g.text("Cheeky's version", s, "version");
    g.text("Ready", s, "ready");
    g.text("Render API", s, "render_api");
    g.text("Headset submission API", s, "submission_api");
    g.add("Game's DLSS", found == "active" ? "In use" + (apis.empty() ? "" : " (" + apis + ")") : found == "intercepted" ? "Hooked, waiting for a call"
        : found == "not_used" ? "Not found" : found == "unknown" ? "Not found, Cheeky joined late" : unknown);
    for (const auto api : json_objects(json_member(s, "apis"))) if (number(api, "evaluations") > 0) g.text("Foveated DLSS", api, "state");
    g.text("DLSS 5", s, "nr");
    if (has_text(nr, "skip_reason")) g.text("DLSS 5 skipped", nr, "skip_reason");
    g.add("Frame Gen", !flag(fg, "layer_present") ? "The OpenXR layer is not loaded" : !flag(fg, "controls_supported") ? "The OpenXR layer is too old"
        : !flag(fg, "compatible_session") ? "Waiting for an OpenXR session" : plain(fg, "state"));
    if (has_text(fg, "diagnostic")) g.text("Frame Gen's last message", fg, "diagnostic");
    g.add("Stereo alignment", alignment(number(json_member(s, "gaze"), "alignment")));
    if (quad(s)) g.text("Quad views", json_member(s, "quad_views"), "status");
    g.text("NVIDIA DLSS override", s, "nvidia_override_status");
    if (const auto lower = json_member(s, "d3d12_lower_hook_active"); !lower.empty())
        g.add("DLSS hook, DX12", std::string(lower == "true" ? "Lower" : "Higher") + (flag(s, "d3d12_hook_restart_required") ? ", changes after a restart" : ""));
    g.text("Command observer ready", json_member(s, "observer"), "ready");
    return g;
}
inline Group load(Json s) {
    Group g("Load and memory");
    const auto load = json_member(s, "system_load"), memory = json_member(s, "gpu_memory"), local = json_member(memory, "local"), shared = json_member(memory, "nonlocal");
    const bool cpu = flag(load, "valid"), gpu = cpu && flag(load, "gpu_valid");
    const auto percent = [&](bool valid, const char* key) { return valid ? print("%.0f%%", number(load, key)) : unknown; };
    g.add("CPU, whole PC", percent(cpu, "cpu_total_percent"));
    g.add("CPU, busiest core", percent(cpu, "cpu_busiest_core_percent"));
    g.add("CPU, game", percent(cpu, "cpu_game_percent"));
    g.add("GPU, whole PC", percent(gpu, "gpu_busy_percent"));
    g.add("GPU, game", percent(gpu, "gpu_game_percent"));
    g.add("GPU, video encode", percent(gpu, "gpu_encode_percent"));
    g.text("Graphics card", memory, "adapter");
    if (const auto all = number(memory, "dedicated_capacity_bytes"); all > 0) g.add("Video memory, whole PC", gigabytes(number(load, "vram_used_bytes")) + " of " + gigabytes(all));
    if (flag(local, "valid")) {
        g.add("Video memory, game", gigabytes(number(local, "usage_bytes")) + " of " + gigabytes(number(local, "budget_bytes")) + " allowed");
        g.add("Video memory, game's peak", gigabytes(number(local, "peak_bytes")));
    }
    if (flag(shared, "valid")) g.add("Shared memory, game", gigabytes(number(shared, "usage_bytes")));
    const auto nr = json_member(s, "nr_details"), settings = json_member(s, "settings");
    const auto used = [&](const char* label, double bytes, bool on) { g.add(label, bytes > 0 ? "About " + print("%.0f MB", bytes / 1048576) : on ? unknown : "Off"); };
    const bool frame_gen = flag(settings, "FgEnabled"), dlss5 = flag(settings, "NrEnabled");
    used("Video memory, Frame Gen", frame_gen ? number(json_member(memory, "fg_resources"), "known_resource_bytes") : 0, frame_gen);
    used("Video memory, DLSS 5", dlss5 ? number(nr, "vram_bytes") : 0, dlss5);
    if (dlss5 && number(nr, "model_vram_bytes") > 0) used("  Its model", number(nr, "model_vram_bytes"), true);
    return g;
}
inline Group rates(Json s) {
    Group g("Foveated DLSS, on and off", "Keeps the last value of each. To compare, turn it off and on for two seconds each in the same scene.");
    const auto frame = json_member(s, "frame");
    const double off = number(frame, "sr_disabled_ms"), on = number(frame, "sr_enabled_ms");
    const auto fps = [](double time) { return time > 0 ? print("%.1f fps, %.2f ms", 1000 / time, time) : unknown; };
    g.add("Now", fps(number(frame, "present_ms")));
    g.add("Off", fps(off));
    g.add("On", fps(on));
    const bool both = off > 0 && on > 0;
    g.add("Gain", both ? print("%+.1f fps (%+.1f%%)", 1000 / on - 1000 / off, 100 * (off / on - 1)) : unknown);
    g.add("Frame time", both ? print("%+.2f ms (%+.1f%%)", on - off, 100 * (on - off) / off) : unknown);
    return g;
}
inline Group upscaling(Json s, Json api, bool dx11) {
    Group g(dx11 ? "Upscaling, DX11" : "Upscaling, DX12", "Times are for one DLSS call, usually one eye.");
    const auto settings = json_member(s, "settings"), crop = json_member(api, "crop");
    const bool on = flag(settings, "Enabled"), periphery = flag(settings, "PeripheralDlaa"), views = quad(s);
    const double iw = number(api, "input_width"), ih = number(api, "input_height"), ow = number(api, "output_width"), oh = number(api, "output_height");
    g.text("State", api, "state");
    g.add("Game renders at", size(iw, ih));
    g.add("Upscaled to", size(ow, oh));
    g.add("Focus renders at", region(crop, "input_width", "input_height", "input_x", "input_y", iw, ih));
    g.add("Focus upscaled to", region(crop, "output_width", "output_height", "output_x", "output_y", ow, oh));
    g.add("Motion vectors", size(api, "motion_width", "motion_height"));
    g.text("Motion vector size", api, "motion_space");
    g.time(views ? "Game's DLSS, center" : "Whole image", api, "native_ms");
    if (views) g.time("Game's DLSS, periphery", api, "native_peripheral_ms");
    g.time("Focus area", api, "foveated_ms");
    if (periphery) {
        g.time("Periphery", api, "peripheral_ms");
        if (dx11 && number(api, "peripheral_total_ms") > 0) {
            g.time("Periphery, preparation", api, "peripheral_preparation_ms");
            g.time("Periphery, with preparation", api, "peripheral_total_ms");
        }
    }
    g.add("Saved by the focus area", saved(number(api, "native_ms"), number(api, "foveated_ms")));
    if (dx11) {
        g.text("Path", api, "execution_path");
        if (const double transport = number(api, "transport_ms"); transport > 0) {
            g.text("DX12 transport", api, "transport_status");
            g.add("Time with transport", ms(transport));
            const int order = static_cast<int>(number(settings, "NrProcessingOrder"));
            const bool nr = flag(settings, "NrEnabled") && order != 2, on_focus = flag(settings, "NrFoveated");
            const double sr = number(api, on ? "foveated_ms" : "native_ms"), outer = on && periphery ? number(api, "peripheral_ms") : 0,
                model = !nr ? 0 : number(api, order == 1 ? (on_focus ? "before_nr_foveated_ms" : "before_nr_full_ms") : (on_focus ? "nr_foveated_ms" : "nr_full_ms"));
            if (sr > 0 && (!nr || model > 0)) g.add("Transport alone", print("%.2f ms", std::max(0., transport - sr - outer - model)));
        }
    }
    g.add("DLSS calls", count(api, "evaluations"));
    g.add("Last result", print("0x%08X", static_cast<std::uint32_t>(number(api, "result"))));
    return g;
}
inline Json vulkan_game_dlss(Json s) {
    const auto api = json_member(s, "vulkan"), game = json_member(s, "game_dlss");
    const bool vulkan = json_member(s, "render_api") == R"("Vulkan")" ||
        (flag(game, "vulkan") && !flag(game, "d3d11") && !flag(game, "d3d12"));
    return vulkan && number(api, "evaluations") > 0 ? api : Json{};
}
inline Json vulkan_game_nr(Json s, Json settings) {
    return number(settings, "NrProcessingOrder") != 2 ? vulkan_game_dlss(s) : Json{};
}
inline bool vulkan_nr_running(Json api, Json settings) {
    return flag(api, "nr_running") && number(api, "nr_order") == number(settings, "NrProcessingOrder");
}
inline std::string vulkan_sr_savings(Json api) {
    return flag(api, "sr_comparable") ? saved(number(api, "game_sr_ms"), number(api, "foveated_sr_ms")) : unknown;
}
inline Group vulkan(Json s) {
    Group g("Upscaling, Vulkan", "GPU times are per DLSS call. Toggle foveation in the same scene to compare SR.");
    const auto api = json_member(s, "vulkan");
    g.text("State", api, "state");
    g.text("Last bypass reason", api, "last_bypass_reason");
    g.add("Game renders at", size(api, "input_width", "input_height"));
    g.add("Upscaled to", size(api, "output_width", "output_height"));
    g.add("DLSS calls", count(api, "evaluations"));
    g.add("Foveated SR calls", count(api, "active"));
    g.counts("Left alone / failed", api, {"passthrough", "failed"});
    const bool rr = number(api, "reconstruction_feature") == 13;
    g.time(rr ? "Game RR GPU time" : "Game SR GPU time", api, "game_sr_ms");
    g.time(rr ? "Foveated RR GPU time" : "Foveated SR GPU time", api, "foveated_sr_ms");
    g.time("Focus area GPU time", api, "sr_focus_ms");
    if (number(api, "sr_periphery_ms") > 0) g.time(rr ? "Periphery RR GPU time" : "Periphery DLAA GPU time", api, "sr_periphery_ms");
    g.add(rr ? "RR GPU time saved" : "SR GPU time saved", vulkan_sr_savings(api));
    g.time("NR GPU time before upscaling", api, "nr_before_ms");
    g.time("NR GPU time after upscaling", api, "nr_after_ms");
    return g;
}
inline Group dlss5(Json s) {
    Group g("DLSS 5", "Each time is for one call and keeps its last value.");
    const auto nr = json_member(s, "nr_details"), u = json_member(nr, "universal");
    const int order = static_cast<int>(number(nr, "processing_order"));
    g.text("State", s, "nr");
    g.add("Applied to", order == 2 ? "Headset image" : order == 1 ? "Game, before upscaling" : "Game, after upscaling");
    g.text("Route", nr, "route");
    g.add("Image", size(nr, "processing_width", "processing_height"));
    g.add("Game's DLSS output", size(nr, "output_width", "output_height"));
    g.add("Area it works on", region(nr, "region_width", "region_height", "region_x", "region_y", number(nr, "processing_width"), number(nr, "processing_height")));
    g.add("Model works at", size(nr, "working_width", "working_height"));
    g.text("HDR", nr, "hdr_input");
    for (const auto api : json_objects(json_member(s, "apis"))) {
        if (number(api, "evaluations") <= 0) continue;
        if (order == 0 || number(api, "after_pipeline_ms") > 0) {
            g.time("After upscaling, whole image", api, "nr_full_ms");
            g.time("After upscaling, focus area", api, "nr_foveated_ms");
            g.add("After upscaling, saved", saved(number(api, "nr_full_ms"), number(api, "nr_foveated_ms")));
            g.time("After upscaling, with DLSS", api, "after_pipeline_ms");
        }
        if (order == 1 || number(api, "before_pipeline_ms") > 0) {
            g.time("Before upscaling, whole image", api, "before_nr_full_ms");
            g.time("Before upscaling, focus area", api, "before_nr_foveated_ms");
            g.add("Before upscaling, saved", saved(number(api, "before_nr_full_ms"), number(api, "before_nr_foveated_ms")));
            g.time("Before upscaling, with DLSS", api, "before_pipeline_ms");
        }
    }
    g.counts("Calls seen / done / failed", nr, {"candidates", "evaluations", "failures"});
    g.add("Last result", print("0x%08X", static_cast<std::uint32_t>(number(nr, "result"))));
    if (!flag(u, "requested")) return g;
    if (!flag(u, "layer_reporting")) g.add("Headset image", "Waiting for the OpenXR layer");
    else {
        g.add("Running, left / right eye", plain(u, "evaluated_left") + " / " + plain(u, "evaluated_right"));
        g.add("Motion", std::string(flag(u, "no_motion") ? "None" : flag(u, "game_motion") ? "Game vectors" : "Optical flow") + (flag(u, "shared_flow") ? ", shared with Frame Gen" : ""));
        g.add("Depth", flag(u, "game_depth") ? "Game depth" : "None");
        g.time("Optical flow", u, "flow_ms");
        g.time("Vectors from it", u, "vectors_ms");
        if (flag(u, "projection_alignment")) g.add("Eyes aligned by", "OpenXR projection");
    }
    if (has_text(u, "reason")) g.text("Skipped", u, "reason");
    g.counts("Done / left alone / restarts", u, {"evaluations", "fallbacks", "resets"});
    return g;
}
inline Group frame_gen(Json s) {
    Group g("Frame Gen");
    const auto fg = json_member(s, "fg"), rates = json_member(fg, "cadence"), automatic = json_member(fg, "automatic"), age = json_member(fg, "presentation"),
        match = json_member(fg, "game_resolution_match"), views = json_member(s, "quad_views"), guides = json_member(views, "fg");
    g.text("State", fg, "state");
    const auto fps = [&](const char* key) { return flag(rates, "valid") ? print("%.1f fps", number(rates, key)) : unknown; };
    g.add("Game", fps("game_fps"));
    g.add("Real frames shown", fps("native_fps"));
    g.add("New frames shown", fps("generated_fps"));
    g.add("Both, without repeats", fps("unique_fps"));
    g.add("Headset", number(rates, "refresh_hz") > 0 ? print("%.0f Hz", number(rates, "refresh_hz")) : unknown);
    if (flag(automatic, "enabled")) g.add("Automatic multiplier", !flag(automatic, "supported") ? "Needs a newer OpenXR layer" : print("%.0fx chosen, %.0fx shown, up to %.0fx",
        number(automatic, "selected"), number(automatic, "presented"), number(automatic, "maximum")) + (flag(automatic, "valid") ? "" : ", measuring"));
    g.counts("Real / new / repeated frames", fg, {"native_frames", "generated_frames", "fallback_frames"});
    if (flag(match, "known")) {
        g.add("Game's image", size(match, "game_width", "game_height"));
        g.add("Headset's image", size(match, "eye_width", "eye_height"));
    }
    // From being captured to being handed to the headset.
    const bool real = number(age, "native_samples") > 0, made = number(age, "generated_samples") > 0;
    g.add("Age of a real frame", real ? ms(age, "native_age_ms") : unknown);
    g.add("Age of a new frame", made ? ms(age, "generated_age_ms") : unknown);
    g.add("Age of its newest source", made ? ms(age, "newest_input_age_ms") : unknown);
    if (flag(views, "active") && !flag(views, "fg_outer_guides")) {
        g.counts("Views captured / paired", guides, {"snapshots", "guide_pairs"});
        g.add("Capture stage (8: ready)", count(guides, "capture_stage"));
        g.add("Assembly stage (4: ready)", count(guides, "assembly_stage"));
    } else {
        g.add("Motion and depth captured", count(fg, "captured_guides"));
        g.text("Matched to frames", fg, "match_reason");
    }
    g.text("Straight to the headset image", json_member(fg, "direct_output"), "reason_text");
    return g;
}
// In the order the GPU does them.
inline Group frame_gen_gpu(Json s) {
    Group g("Frame Gen, GPU time", "Both eyes, average / latest. The steps run at different rates and can overlap, so their sum is not the frame time.");
    const auto fg = json_member(s, "fg"), gpu = json_member(fg, "performance"), extra = json_member(fg, "overhead"), batch = json_member(fg, "batch_timing"), settings = json_member(s, "settings");
    if (!flag(gpu, "supported")) { g.add("Times", "Need a newer OpenXR layer"); return g; }
    if (!flag(gpu, "gpu_valid")) { g.add("Times", !flag(gpu, "gpu_supported") && number(gpu, "gpu_samples") <= 0 ? "Frame Gen has not run yet" : "Waiting for the first sample"); return g; }
    const bool without_game = flag(json_member(s, "game_dlss"), "fg_fallback"), foveated = number(gpu, "foveated_eyes") > 0;
    const auto method = [&](const char* key) { const auto m = static_cast<unsigned>(number(settings, key)); return without_game ? cheeky_fg_without_game(m) : m; };
    const auto center = method("FgCenterMethod"), periphery = method("FgPeripheralMethod");
    // The layer's own DX11 path, which makes both areas in one go.
    const bool direct = json_member(s, "renderer") == "0" && !(flag(settings, "NrEnabled") && number(settings, "NrProcessingOrder") == 2) && cheeky_fg_shader(center) &&
        (!foveated || cheeky_fg_shader(periphery) || periphery == cheeky_fg_previous);
    const bool stages = flag(extra, "supported");
    if (!direct) {
        g.add(foveated ? "Focus area made at" : "Made at", size(gpu, "center_width", "center_height"));
        if (foveated) g.add("Periphery made at", size(gpu, "peripheral_width", "peripheral_height"));
    }
    g.add("Each eye", size(gpu, "output_width", "output_height"));
    const auto step = [&](const char* label, const std::string& key) { g.pair(label, extra, key + "_ms", key + "_last_ms", number(extra, (key + "_samples").c_str()) > 0); };
    if (stages) { step("Capturing motion and depth", "guide"); step("Capturing the image", "capture"); }
    if (direct) g.pair("Making a new frame", gpu, "total_ms", "total_last_ms");
    else {
        g.pair("Preparation", gpu, "preparation_ms", "preparation_last_ms");
        g.pair(foveated ? "Focus area" : "Whole image", gpu, "center_ms", "center_last_ms");
        g.pair(foveated ? "Periphery and assembly" : "Resizing", gpu, "periphery_ms", "periphery_last_ms");
        g.pair("Making a new frame, total", gpu, "total_ms", "total_last_ms");
    }
    if (stages) {
        if (!direct) step("Copying the new frame", "publication");
        step("Copying to the headset", "upload");
        double sum = number(gpu, "total_ms"), last = number(gpu, "total_last_ms");
        for (const auto* key : {"guide", "capture", "publication", "upload"}) {
            sum += number(extra, (std::string(key) + "_ms").c_str());
            last += number(extra, (std::string(key) + "_last_ms").c_str());
        }
        if (!direct) g.add("Sum of these steps", print("%.2f / %.2f ms", sum, last));
    }
    if (!flag(batch, "valid")) return g;
    const bool flow = number(batch, "optical_regions") > 0, apart = flag(batch, "optical_separated");
    g.pair("For each real frame", batch, "batch_ms", "batch_last_ms");
    if (flow && apart) g.pair("Optical flow", batch, "optical_ms", "optical_last_ms");
    for (const auto phase : json_objects(json_member(batch, "phases")))
        g.pair("New frame " + count(phase, "index") + (flow && !apart && number(phase, "index") == 1 ? ", with optical flow" : ""), phase, "ms", "last_ms");
    return g;
}
inline Group pacing(Json s) {
    Group g("Frame Gen, waiting", "CPU time, average / latest. Waits can overlap.");
    const auto t = json_member(json_member(s, "fg"), "pacing_timeline");
    for (const auto& [label, key] : {std::pair{"Game waits for its turn", "game_wait_credit"}, {"Game waits to begin", "game_begin_gate"}, {"Headset waits for a frame", "presenter_content"},
            {"Game's turn held back", "credit_deferred"}, {"Clock late by", "clock_late"}, {"Handing over a real frame", "native_xr_end"}, {"Handing over a new frame", "generated_xr_end"},
            {"New frame, start to finish", "fg_submit_to_complete"}})
        g.pair(label, t, std::string(key) + "_ms", std::string(key) + "_last_ms");
    return g;
}
inline Group eye_tracking(Json s) {
    Group g("Eye tracking");
    const auto gaze = json_member(s, "gaze"), ovr = json_member(s, "libovr"), pvr = json_member(ovr, "pvr");
    // Straight from the OpenXR layer: what matches a DLSS call to an eye has no part in it.
    const bool live = flag(gaze, "live");
    g.text("Headset software", gaze, "runtime");
    g.text("Cheeky's part loaded", gaze, "layer");
    g.text("Their versions fit", gaze, "abi");
    g.add("Latest sample", json_member(gaze, "age_ms").empty() ? unknown : print("%.0f ms ago", number(gaze, "age_ms")));
    const auto flags = static_cast<unsigned>(number(gaze, "status_flags"));
    g.add("Focus area follows them", json_member(json_member(s, "settings"), "CenterMode") == "0" ? "Off" : flag(gaze, "using_gaze") ? "Yes" : "Not right now");
    for (const auto& [label, bit] : {std::pair{"Headset tracks eyes", CHEEKY_GAZE_STATUS_SYSTEM_SUPPORTED}, {"Game is in front", CHEEKY_GAZE_STATUS_SESSION_FOCUSED},
            {"Eye input active", CHEEKY_GAZE_STATUS_ACTION_ACTIVE}, {"Eyes found", CHEEKY_GAZE_STATUS_GAZE_VALID}, {"Images matched to eyes", CHEEKY_GAZE_STATUS_MAPPING_READY}})
        if (!live || bit != CHEEKY_GAZE_STATUS_MAPPING_READY) g.add(label, gaze.empty() ? unknown : flags & bit ? "Yes" : "No");
    if (!live) g.text("More than one match", gaze, "ambiguous");
    if (flag(ovr, "hooked")) {
        g.text("LibOVR", ovr, "module");
        g.text("LibOVR layer layout", ovr, "layout");
        g.counts("LibOVR frames / with stereo", ovr, {"frames", "projection_frames"});
        g.text("Pimax client", pvr, "client");
        g.text("Pimax session found", pvr, "session_captured");
        g.text("Pimax gives gaze", pvr, "gaze_valid");
        g.add("Pimax samples", count(pvr, "valid_samples"));
    }
    const auto eyes = json_objects(json_member(gaze, "eyes"));
    for (std::size_t i = 0; i < eyes.size() && i < 2; ++i) {
        const auto eye = eyes[i];
        const std::string side = i ? "Right eye" : "Left eye";
        if (live) {
            if (flags & CHEEKY_GAZE_STATUS_GAZE_VALID) g.add(side + " looks at", print("%.3f, %.3f", number(eye, "center_u"), number(eye, "center_v")));
            if (number(eye, "alignment") > 0) g.add(side + ", straight ahead", print("%.3f, %.3f", number(eye, "aligned_u"), number(eye, "aligned_v")));
            continue;
        }
        g.add(side, (flag(eye, "mapped") ? "Found, " + count(eye, "stable_matches") + " matches" : std::string("Not found")) + (flag(eye, "layout") ? ", by hand" : ""));
        g.add(side + ", DLSS view", plain(eye, "view_id"));
        g.add(side + ", aligned by", alignment(number(eye, "alignment")));
        g.add(side + ", center", print("%.3f, %.3f", number(eye, "aligned_u"), number(eye, "aligned_v")));
        if (flags & CHEEKY_GAZE_STATUS_GAZE_VALID) g.add(side + ", gaze", print("%.3f, %.3f", number(eye, "center_u"), number(eye, "center_v")));
        g.add(side + ", moved by", print("%.0f, %.0f px", number(eye, "delta_x"), number(eye, "delta_y")));
    }
    return g;
}
inline Group views(Json s) {
    Group g("DLSS calls by view", "Each image the game has DLSS make, such as one per eye.");
    const auto gaze = json_member(s, "gaze");
    g.counts("Known / in use / ever used", gaze, {"registered_views", "receiving_views", "evaluated_views"});
    for (const auto view : json_objects(json_member(s, "view_details"))) {
        std::string text = plain(view, "activity") + "\n" + count(view, "evaluation_calls") + " calls";
        if (const auto last = json_member(view, "last_evaluation_age_ms"); last != "null" && !last.empty()) text += print(", last %.0f ms ago", parse_number(last));
        text += "\n" + size(view, "input_width", "input_height") + " to " + size(view, "output_width", "output_height");
        if (flag(view, "has_geometry")) text += "\nFocus " + size(view, "crop_width", "crop_height") + print(" at %.0f, %.0f", number(view, "crop_x"), number(view, "crop_y"));
        text += "\n" + plain(view, "mapping");
        if (const auto part = plain(view, "region"); part != "Unknown" && part != unknown) text += ", " + part;
        g.add(plain(view, "eye") + ", " + plain(view, "api") + "\nID " + plain(view, "id") + ", " + plain(view, "generation"), text);
    }
    return g;
}
// One number from a "name key=value key=value" line of the eye identity
// summary; -1 when the key is missing.
inline double summary_field(std::string_view line, std::string_view key) {
    for (std::size_t at = line.find(key); at != std::string_view::npos; at = line.find(key, at + 1)) {
        if ((at && line[at - 1] != ' ') || at + key.size() >= line.size() || line[at + key.size()] != '=') continue;
        return parse_number(line.substr(at + key.size() + 1, line.find(' ', at) == std::string_view::npos
            ? std::string_view::npos : line.find(' ', at) - at - key.size() - 1));
    }
    return -1;
}
// A JSON text whose lines matter: json_text turns line breaks into spaces.
// The runtime writes a line break as \n or \u000a.
inline std::string summary_lines(std::string_view raw) {
    std::string text;
    if (raw.size() < 2 || raw.front() != '"') return text;
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 2 >= raw.size()) { text += raw[i]; continue; }
        const char c = raw[++i];
        if (c == 'u') {
            const bool line_break = raw.substr(i + 1, 4) == "000a" || raw.substr(i + 1, 4) == "000A";
            text += line_break ? '\n' : ' ';
            i += 4;
        } else text += c == 'n' ? '\n' : c == 't' || c == 'r' ? ' ' : c;
    }
    return text;
}
// Independent eye identity checks, shadow only: how often each one agrees
// with the eye mapping in use, and what the GPU ones cost.
inline void eye_identity(Group& g, std::string_view summary) {
    static constexpr std::pair<std::string_view, const char*> names[]{{"camera_position", "Camera position"},
        {"projection", "Projection"}, {"resource_identity", "Same image"}, {"atlas_subrect", "Atlas position"},
        {"ngx_projection", "DLSS projection"}, {"host_declared", "Host says"}, {"release_order", "Release order"},
        {"single_handle_alternation", "One image, alternating"}, {"depth_disparity", "Depth disparity"},
        {"thumbnail_match", "Image match"}, {"motion_vector_vote", "Motion vectors"}};
    bool heading{};
    const auto title = [&] { if (!heading) g.add("Eye identity checks", "Agree / disagree\nNo verdict, no mapping"); heading = true; };
    for (std::size_t start = 0; start < summary.size();) {
        auto end = summary.find('\n', start);
        if (end == std::string_view::npos) end = summary.size();
        const auto line = summary.substr(start, end - start);
        start = end + 1;
        const auto name = line.substr(0, line.find(' '));
        const auto word = [&](std::string_view key) {
            const auto at = line.find(std::string(" ") + std::string(key) + "=");
            if (at == std::string_view::npos) return std::string_view{};
            const auto value = line.substr(at + key.size() + 2);
            return value.substr(0, value.find(' '));
        };
        if (name == "vote") {
            title();
            const auto decision = word("decision");
            g.add("  Decision", std::string(word("mode") == "markers" ? "Markers decide; checks would " : "Checks: ") +
                (decision == "swap" ? "swap the eyes" : decision == "keep" ? "keep the eyes" : "not sure yet"));
            g.add("  Vote by group", print("Image %.1f, scene %.1f, camera %.1f\nLayout %.1f, order %.1f\nTotal %.1f (swap above 3, keep below -3)",
                summary_field(line, "image"), summary_field(line, "scene"), summary_field(line, "camera"),
                summary_field(line, "layout"), summary_field(line, "order"), summary_field(line, "total")));
            g.add("  Swaps / kept", print("%.0f / %.0f, %.0f provisional", summary_field(line, "swaps"), summary_field(line, "confirms"),
                summary_field(line, "provisional")));
            if (summary_field(line, "inconsistent") > 0) g.add("  Checks split", "A group is split; it cannot swap the eyes");
            if (summary_field(line, "would_swap") > 0) g.add("  Would have swapped", print("%.0f", summary_field(line, "would_swap")));
            g.add("  Not counted while settling", print("%.0f", summary_field(line, "settle_skipped")));
            continue;
        }
        if (name == "burst") {
            title();
            g.add("  Fast checks (bursts)", print("%.0f, %.0f cycles%s\nSettled %.0f, ran out %.0f, checks split %.0f",
                summary_field(line, "count"), summary_field(line, "cycles"), summary_field(line, "active") > 0 ? ", running now" : "",
                summary_field(line, "settled"), summary_field(line, "timeouts"), summary_field(line, "inconsistent")));
            g.add("  Time to settle", print("%.0f ms avg, %.0f max, %.0f last", summary_field(line, "settle_ms_avg"),
                summary_field(line, "settle_ms_max"), summary_field(line, "settle_ms_last")));
            if (summary_field(line, "swap_ms_last") >= 0 && summary_field(line, "swap_ms_max") > 0)
                g.add("  Start to swap", print("%.0f ms avg, %.0f max, %.0f last", summary_field(line, "swap_ms_avg"),
                    summary_field(line, "swap_ms_max"), summary_field(line, "swap_ms_last")));
            g.add("  Started by", print("Disagreement %.0f, new DLSS %.0f\nDLSS released %.0f, size or place %.0f, new mapping %.0f",
                summary_field(line, "trigger_disagreement"), summary_field(line, "trigger_created"),
                summary_field(line, "trigger_released"), summary_field(line, "trigger_size"), summary_field(line, "trigger_remap")));
            continue;
        }
        if (name == "gpu_cost") {
            const auto rest = line.substr(line.find(' ') + 1);
            const auto part = rest.substr(rest.find(' ') + 1);
            const auto what = part.substr(0, part.find(' '));
            if (what.find('=') != std::string_view::npos) {
                title();
                g.add("  GPU checks", print("%.0f, GPU %.2f ms avg, %.2f max\nReading results %.2f ms avg, %.2f max\n%.0f KB of video memory",
                    summary_field(line, "cycles"), summary_field(line, "gpu_us_avg") / 1000, summary_field(line, "gpu_us_max") / 1000,
                    summary_field(line, "decode_us_avg") / 1000, summary_field(line, "decode_us_max") / 1000, summary_field(line, "private_kb")));
            } else if (what == "thumbnail_compare") {
                g.add("  Image match compared on", print("GPU %.0f, CPU %.0f", summary_field(line, "gpu"), summary_field(line, "cpu")));
            } else {
                for (const auto& [key, label] : names)
                    if (key == what)
                        g.add(std::string("  ") + label + " cost", print("GPU %.3f ms avg, %.3f max\nRecording %.3f ms per check",
                            summary_field(line, "gpu_us_avg") / 1000, summary_field(line, "gpu_us_max") / 1000,
                            summary_field(line, "record_us_per_cycle") / 1000));
            }
            continue;
        }
        for (const auto& [key, label] : names) {
            if (key != name) continue;
            const double agree = summary_field(line, "agree"), disagree = summary_field(line, "disagree"),
                none = summary_field(line, "abstain"), unassigned = summary_field(line, "unassigned");
            if (agree + disagree + none + unassigned <= 0) break; // never had an input
            title();
            std::string text = print("%.0f / %.0f\n%.0f, %.0f", agree, disagree, none, unassigned);
            if (const double weight = summary_field(line, "weight"); weight > 0) text += print("\nWeight %.2f", weight);
            const double calibrated = summary_field(line, "calibrated_agree") + summary_field(line, "calibrated_disagree");
            if (calibrated > 0)
                text += print("\nWith calibration %.0f / %.0f", summary_field(line, "calibrated_agree"), summary_field(line, "calibrated_disagree"));
            if (summary_field(line, "shared_camera") > 0) text += print("\nOne camera %.0f", summary_field(line, "shared_camera"));
            g.add(std::string("  ") + label, text);
            break;
        }
    }
}
inline Group calibration(Json s) {
    Group g("Eye calibration");
    const auto c = json_member(s, "eye_calibration"), last = json_member(c, "last_rejection");
    const auto two = [&](const char* label, const char* a, const char* b, const char* pattern = "%.1f / %.1f ms") { g.add(label, print(pattern, number(c, a), number(c, b))); };
    g.text("State", c, "status");
    g.text("Method", c, "active_method");
    g.text("Works through", c, "backend");
    g.counts("Corrections / updates", c, {"corrections", "applied"});
    g.counts("Good / all samples", c, {"valid", "completed"});
    g.counts("Skipped / unfinished samples", c, {"skipped", "in_flight"});
    g.counts("Full searches / successful", c, {"full_calibration_attempts", "full_calibration_successes"});
    g.text("Reason for the last one", c, "full_calibration_reason");
    g.add("Started over", count(c, "recalibration_requests"));
    g.add("Failed checks in a row", count(c, "verification_failure_streak") + " of " + count(json_member(c, "placement_search"), "verification_failure_limit"));
    g.text("Left view", c, "left_view");
    g.text("Right view", c, "right_view");
    if (number(last, "sequence") > 0) {
        g.text("Last failure", last, "marker_failure_detail");
        g.counts("  Sample / calls / source", last, {"sequence", "evaluations", "source_mask"});
        g.text("  One image for both eyes", last, "shared_source_assumed");
        g.text("  Too much motion", last, "motion_unreliable");
        g.add("  Markers moved by", print("%.1f, %.1f px", number(last, "marker_error_x_px"), number(last, "marker_error_y_px")));
        const auto patches = json_objects(json_member(last, "patch_search_diagnostics"));
        for (std::size_t i = 4; i < patches.size() && i < 12; ++i) if (number(patches[i], "positions") > 0)
            g.add("  Marker " + std::to_string(i), print("Score %.3f, %.0f of 25 bits\nContrast %.3f, too low in %.0f\n%.0f places, best %.0f bits", number(patches[i], "best_sampled_score"),
                number(patches[i], "bits_at_best_score"), number(patches[i], "contrast_at_best_score"), number(patches[i], "low_contrast_positions"), number(patches[i], "positions"), number(patches[i], "best_coarse_bits")));
    }
    g.add("CPU time per frame", print("%.2f us", number(c, "cpu_us_per_frame")));
    g.add("GPU time", number(c, "gpu_samples") > 0 ? print("%.2f us", number(c, "gpu_us")) : plain(c, "gpu_timing_status"));
    g.add("Result arrives after", print("%.1f frames", number(c, "latency_frames")));
    g.add("Checking, per frame", print("%.2f us", number(c, "verification_cpu_us_per_frame")));
    two("Checking, last / longest", "verification_last_ms", "verification_peak_ms", "%.2f / %.2f ms");
    g.counts("Checked exact / near / wide", c, {"verification_exact", "verification_nearby", "verification_broad"});
    if (number(c, "search_timing_samples") > 0) {
        two("Full search, left / right", "search_left_ms", "search_right_ms");
        g.add("Full search, longest", print("%.1f ms", number(c, "max_search_ms")));
    }
    if (number(c, "capture_timing_samples") > 0) {
        two("Getting images, left / right", "capture_total_left_ms", "capture_total_right_ms");
        two("  Setup", "capture_setup_left_ms", "capture_setup_right_ms");
        two("  Waiting for the GPU", "capture_wait_left_ms", "capture_wait_right_ms");
        two("  Mapping", "capture_map_left_ms", "capture_map_right_ms");
        two("  Copying", "capture_copy_left_ms", "capture_copy_right_ms");
        g.add("Slowest image", print("%.1f ms, %s eye\n%.0f x %.0f, sample %.0f", number(c, "max_capture_ms"), number(c, "peak_capture_eye") == 0 ? "left" : "right",
            number(c, "peak_capture_width"), number(c, "peak_capture_height"), number(c, "peak_capture_sequence")));
        g.add("  Its parts", print("Setup %.1f, GPU %.1f ms\nCopy %.1f, other %.1f ms\nMapping %.1f ms, %.0f tries", number(c, "peak_capture_setup_ms"), number(c, "peak_capture_wait_ms"),
            number(c, "peak_capture_copy_ms"), number(c, "peak_capture_other_ms"), number(c, "peak_capture_map_ms"), number(c, "peak_capture_map_polls")));
    }
    eye_identity(g, summary_lines(json_member(s, "eye_identity_shadow")));
    return g;
}
}

// ---- For the pages ----
// Empty while the feature is not running.
inline std::vector<Stat> upscaling_stats(std::string_view snapshot) {
    using namespace stats;
    if (const auto api = vulkan_game_dlss(snapshot); !api.empty()) {
        const auto settings = json_member(snapshot, "settings");
        std::vector<Stat> out{{"Game renders at", size(api, "input_width", "input_height")}, {"Upscaled to", size(api, "output_width", "output_height")}};
        const bool foveated = flag(settings, "Enabled"), rr = number(api, "reconstruction_feature") == 13;
        const auto gpu_ms = number(api, foveated ? "foveated_sr_ms" : "game_sr_ms");
        if (gpu_ms > 0) out.push_back({"GPU time per call", ms(gpu_ms)});
        if (foveated) {
            if (const auto focus = number(api, "sr_focus_ms"); focus > 0) out.push_back({"  Focus area", ms(focus)});
            if (const auto periphery = number(api, "sr_periphery_ms"); (rr || flag(settings, "PeripheralDlaa")) && periphery > 0)
                out.push_back({rr ? "  Periphery RR" : "  Periphery DLAA", ms(periphery)});
            if (flag(api, "sr_comparable")) out.push_back({rr ? "RR GPU time saved" : "SR GPU time saved", vulkan_sr_savings(api)});
        }
        return out;
    }
    Json api;
    for (const auto one : json_objects(json_member(snapshot, "apis"))) if (number(one, "evaluations") > number(api, "evaluations")) api = one;
    if (api.empty()) return {};
    const auto crop = json_member(api, "crop");
    std::vector<Stat> out{{"Game renders at", size(api, "input_width", "input_height")}, {"Upscaled to", size(api, "output_width", "output_height")}};
    if (flag(json_member(snapshot, "settings"), "Enabled") && number(crop, "input_width") > 0) {
        out.push_back({"Focus renders at", size(crop, "input_width", "input_height")});
        out.push_back({"Focus upscaled to", size(crop, "output_width", "output_height")});
    }
    add_pass(out, snapshot, "DLSS-SR", "  Other");
    return out;
}
inline std::vector<Stat> frame_gen_stats(std::string_view snapshot) {
    using namespace stats;
    const auto fg = json_member(snapshot, "fg"), gpu = json_member(fg, "performance"), rates = json_member(fg, "cadence");
    if (!flag(fg, "active")) return {};
    std::vector<Stat> out;
    if (flag(rates, "valid")) out.push_back({"Frame rate", print("%.0f to %.0f fps", number(rates, "game_fps"), number(rates, "unique_fps"))});
    if (flag(gpu, "gpu_valid")) {
        const bool foveated = number(gpu, "foveated_eyes") > 0;
        out.push_back({"Each eye", size(gpu, "output_width", "output_height")});
        if (number(gpu, "center_width") > 0) out.push_back({foveated ? "Focus made at" : "Made at", size(gpu, "center_width", "center_height")});
        if (foveated && number(gpu, "peripheral_width") > 0) out.push_back({"Periphery made at", size(gpu, "peripheral_width", "peripheral_height")});
    }
    add_pass(out, snapshot, "FRAME GEN", "  Flow, setup");
    return out;
}
inline std::vector<Stat> dlss5_stats(std::string_view snapshot) {
    using namespace stats;
    const auto settings = json_member(snapshot, "settings");
    if (const auto api = vulkan_game_nr(snapshot, settings); !api.empty()) {
        if (!flag(settings, "NrEnabled") || !vulkan_nr_running(api, settings)) return {};
        const bool before = number(settings, "NrProcessingOrder") == 1;
        const auto gpu_ms = number(api, before ? "nr_before_ms" : "nr_after_ms");
        if (gpu_ms <= 0) return {};
        const auto image = size(api, before ? "nr_before_width" : "nr_after_width", before ? "nr_before_height" : "nr_after_height");
        std::vector<Stat> out;
        if (image != unknown) out.push_back({"Image", image});
        out.push_back({"GPU time per call", ms(gpu_ms)});
        return out;
    }
    const auto nr = json_member(snapshot, "nr_details");
    if (number(nr, "run_state") != 2) return {};
    std::vector<Stat> out{{"Image", size(nr, "processing_width", "processing_height")}};
    if (const auto area = size(nr, "region_width", "region_height"); area != unknown && area != out[0].value) out.push_back({"Focus area", area});
    out.push_back({"Model works at", size(nr, "working_width", "working_height")});
    add_pass(out, snapshot, "DLSS 5", "  Other");
    return out;
}

// ---- For Diagnostics ----
inline std::vector<StatGroup> detailed_stats(std::string_view snapshot) {
    using namespace stats;
    std::vector<StatGroup> out;
    const auto game = json_text(json_member(json_member(snapshot, "game_dlss"), "state"));
    const bool game_dlss = game != "not_used" && game != "unknown";
    out.push_back(state(snapshot));
    out.push_back(load(snapshot));
    const auto apis = json_objects(json_member(snapshot, "apis"));
    for (std::size_t i = 0; i < apis.size(); ++i) if (number(apis[i], "evaluations") > 0) out.push_back(upscaling(snapshot, apis[i], i == 0));
    if (number(json_member(snapshot, "vulkan"), "evaluations") > 0 ||
        json_text(json_member(snapshot, "render_api")) == "Vulkan") out.push_back(vulkan(snapshot));
    if (game_dlss) out.push_back(rates(snapshot));
    out.push_back(dlss5(snapshot));
    out.push_back(frame_gen(snapshot));
    if (flag(json_member(snapshot, "settings"), "FgEnabled")) { out.push_back(frame_gen_gpu(snapshot)); out.push_back(pacing(snapshot)); }
    out.push_back(eye_tracking(snapshot));
    if (game_dlss) out.push_back(views(snapshot));
    if (game_dlss && !quad(snapshot)) out.push_back(calibration(snapshot));
    return out;
}
}
