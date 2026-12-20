#pragma once
// Reads the few parts of the runtime's status JSON that the companion shows.
#include "games.hpp"
#include "pages.hpp"
#include "stats.hpp"
#include "../shared/performance_numbers.hpp"
#include <array>
#include <initializer_list>
#include <optional>

namespace cheeky::companion {
inline Values settings_values(const Settings& settings) {
    Values values;
    std::istringstream lines(foveated_dlss::serialize_settings(settings));
    std::string line;
    while (std::getline(lines, line))
        if (const auto split = line.find('='); split != line.npos) values[line.substr(0, split)] = parse_number(std::string_view(line).substr(split + 1));
    values["PreviewGazeFallback"] = settings.preview_gaze_fallback; // Kept only while the game runs.
    values["FovCropPreview"] = settings.fov_crop.preview;
    return values;
}

enum class Seen : DWORD { unknown, no, yes };
// One of the views of a game that draws a wide and a center view per eye.
struct QuadView { int number{}, role{}; std::string name, id, generation; };
struct QuadOutputSize {
    unsigned width{}, height{};
    bool operator==(const QuadOutputSize&) const = default;
};
struct LoadedDlss { int kind{}; FileVersion version{}; std::filesystem::path path; }; // Kinds as in DlssFiles.
struct Status {
    cheeky::fov_crop::PreviewStatus fov_crop_preview{};
    bool running{}, reachable{}, ready{}, detached{}; // detached: turned off while the game runs.
    bool native_vr{};
    bool uevr{}, afw_possible{}; // UEVR runs it, and its AFW rendering is on or not known to be off.
    double game_fps{}, headset_fps{};
    std::string message, frame_gen, dlss5, game_dlss;
    std::vector<LoadedDlss> dlss_files; // In the running game.
    bool lists_dlss{}; // An older Cheeky does not.
    Values settings;
    Seen ray_reconstruction{}, dx11{}, hdr{};
    bool d3d12_dlss{}, vulkan_dlss{};
    bool fg_guides_unavailable{}, fg_using_optiflow{}, fg_vulkan_submission{};
    bool quad{}, quad_fg{}, full_crop{}, consensus_unavailable{}; // As in pages.hpp, namespace fact.
    std::string quad_session, quad_state, calibration;
    std::vector<QuadView> views;
    std::optional<std::array<QuadOutputSize, 4>> quad_output;
    std::optional<cheeky::performance_card::Numbers> performance; // While Diagnostics is open.
    bool report_busy{};
    std::string report_zip;
    std::vector<Stat> upscaling_stats, frame_gen_stats, dlss5_stats; // What each of them works on right now.
    std::vector<StatGroup> details; // Only when asked for.
};
// The other side of performance_card::to_json.
inline cheeky::performance_card::Numbers read_performance(std::string_view json) {
    cheeky::performance_card::Numbers n;
    auto& load = n.load;
    const auto number = [&](const char* name) { return parse_number(json_member(json, name)); };
    const auto state = [&](const char* name) { return std::clamp(static_cast<int>(number(name)), 0, 2); };
    for (const auto& [name, value] : std::initializer_list<std::pair<const char*, double*>>{{"game_fps", &n.game_fps}, {"headset_fps", &n.headset_fps}, {"frame_ms", &n.frame_ms},
            {"low_fps", &n.low_fps}, {"budget_ms", &n.budget_ms}, {"missed", &n.missed}, {"cpu_ms", &n.cpu_ms}, {"cpu_total", &load.cpu_total}, {"cpu_busiest_core", &load.cpu_busiest_core},
            {"gpu_busy", &load.gpu_busy}, {"gpu_3d", &load.gpu_3d}, {"gpu_graphics", &load.gpu_graphics}, {"gpu_compute", &load.gpu_compute}, {"gpu_flow", &load.gpu_flow},
            {"gpu_encode", &load.gpu_encode}, {"gpu_copy", &load.gpu_copy}}) *value = number(name);
    load.cpu_valid = number("cpu_valid") != 0; load.gpu_valid = number("gpu_valid") != 0;
    load.vram_used = static_cast<std::uint64_t>(number("vram_used")); load.vram_total_used = static_cast<std::uint64_t>(number("vram_total_used"));
    load.vram_capacity = static_cast<std::uint64_t>(number("vram_capacity"));
    n.dlss5 = static_cast<Dlss5RunState>(state("dlss5")); n.frame_gen = static_cast<cheeky::performance_card::RunState>(state("frame_gen"));
    for (const auto pass : json_objects(json_member(json, "passes"))) {
        const auto name = json_text(json_member(pass, "name"));
        const auto part = [&](const char* key) { return parse_number(json_member(pass, key)); };
        n.passes.push_back({std::wstring(name.begin(), name.end()), part("total"), part("focus"), part("periphery"), 0, part("split") != 0, part("focus_only") != 0});
    }
    auto frames = json_member(json, "frames");
    if (!frames.empty()) frames.remove_prefix(1); // [
    while (!frames.empty() && frames.front() != ']' && n.frames.size() < 600) {
        const auto end = std::min(frames.find_first_of(",]"), frames.size());
        n.frames.push_back(static_cast<float>(parse_number(frames.substr(0, end))));
        frames.remove_prefix(end < frames.size() && frames[end] == ',' ? end + 1 : end);
    }
    return n;
}
inline Status read_status(std::string_view snapshot, bool details = false) {
    Status status;
    status.running = true;
    status.detached = json_member(snapshot, "attached") == "false";
    status.reachable = !json_member(snapshot, "protocol").empty() && !status.detached;
    status.ready = json_member(snapshot, "ready") == "true";
    const auto crop_preview = parse_number(json_member(snapshot, "fov_crop_preview"));
    if (crop_preview >= 0 && crop_preview <= static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::upload_failed))
        status.fov_crop_preview = static_cast<cheeky::fov_crop::PreviewStatus>(crop_preview);
    status.native_vr = json_text(json_member(snapshot, "host")) == "native_vr";
    status.message = json_text(json_member(snapshot, "message"));
    status.dlss5 = json_text(json_member(snapshot, "nr"));
    const auto settings = json_member(snapshot, "settings");
    if (const auto api = stats::vulkan_game_nr(snapshot, settings); stats::flag(settings, "NrEnabled") && !api.empty())
        status.dlss5 = stats::vulkan_nr_running(api, settings) ? "Running" : "Waiting for a compatible DLSS frame";
    const auto game_dlss = json_member(snapshot, "game_dlss");
    status.game_dlss = json_text(json_member(game_dlss, "state"));
    status.d3d12_dlss = json_member(game_dlss, "d3d12") == "true";
    status.vulkan_dlss = json_member(game_dlss, "vulkan") == "true";
    const auto files = json_member(game_dlss, "files");
    status.lists_dlss = !files.empty();
    for (const auto file : json_objects(files)) {
        const auto kind = json_text(json_member(file, "kind")), version = json_text(json_member(file, "version")), path = json_text(json_member(file, "path"));
        LoadedDlss loaded{kind == "sr" ? 0 : kind == "rr" ? 1 : 2, {}, std::u8string(path.begin(), path.end())};
        auto& v = loaded.version;
        if (sscanf_s(version.c_str(), "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) != 4) v = {};
        status.dlss_files.push_back(std::move(loaded));
    }
    const auto fg = json_member(snapshot, "fg"), cadence = json_member(fg, "cadence");
    status.frame_gen = json_text(json_member(fg, "state"));
    status.fg_guides_unavailable = stats::number(fg, "guide_state") == 1;
    status.fg_using_optiflow = stats::flag(game_dlss, "fg_fallback") && status.fg_guides_unavailable;
    status.fg_vulkan_submission = json_text(json_member(snapshot, "submission_api")) == "Vulkan";
    if (json_member(cadence, "valid") == "true") {
        status.game_fps = parse_number(json_member(cadence, "game_fps"));
        status.headset_fps = parse_number(json_member(cadence, "unique_fps"));
    }
    if (const auto ms = parse_number(json_member(json_member(snapshot, "frame"), "present_ms")); status.game_fps <= 0 && ms > 0)
        status.game_fps = 1000 / ms;
    const auto seen = [](bool known, bool yes) { return !known ? Seen::unknown : yes ? Seen::yes : Seen::no; };
    for (const auto api : json_objects(json_member(snapshot, "apis"))) {
        const auto feature = parse_number(json_member(api, "reconstruction_feature"));
        if (feature != 0 && status.ray_reconstruction != Seen::yes) status.ray_reconstruction = seen(true, feature == 13);
    }
    if (const auto feature = stats::number(stats::vulkan_game_dlss(snapshot), "reconstruction_feature"); feature != 0)
        status.ray_reconstruction = seen(true, feature == 13);
    const auto afw = json_member(snapshot, "afw_experiment");
    status.uevr = json_member(snapshot, "host_supports_afw_projection") == "true";
    status.afw_possible = status.uevr && (json_member(afw, "rendering_mode_known") != "true" || parse_number(json_member(afw, "rendering_mode")) == 3);
    status.dx11 = seen(status.ready, parse_number(json_member(snapshot, "renderer")) == 0);
    const auto nr = json_member(snapshot, "nr_details");
    status.hdr = seen(parse_number(json_member(nr, "evaluations")) > 0, json_member(nr, "hdr_input") == "true");
    const auto quad = json_member(snapshot, "quad_views"), calibration = json_member(snapshot, "eye_calibration");
    status.quad = json_member(quad, "active") == "true";
    status.quad_fg = status.quad && json_member(quad, "fg_outer_guides") != "true";
    status.quad_state = json_text(json_member(quad, "status"));
    status.quad_session = json_text(json_member(quad, "session"));
    if (status.quad) for (const auto view : json_objects(json_member(quad, "sources")))
        status.views.push_back({static_cast<int>(parse_number(json_member(view, "number"))), static_cast<int>(parse_number(json_member(view, "manual_role"))),
            json_text(json_member(view, "role")), json_text(json_member(view, "id")), json_text(json_member(view, "generation"))});
    const auto published = json_objects(json_member(quad, "published"));
    std::array<QuadOutputSize, 4> sizes{};
    if (published.size() == sizes.size()) {
        const auto dimension = [](std::string_view text) {
            unsigned value{};
            if (text.empty()) return value;
            const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
            return result.ec == std::errc{} && result.ptr == text.data() + text.size() ? value : 0u;
        };
        for (unsigned i = 0; i < sizes.size(); ++i)
            sizes[i] = {dimension(json_member(published[i], "width")), dimension(json_member(published[i], "height"))};
        if (std::all_of(sizes.begin(), sizes.end(), [](const auto& size) { return size.width && size.height; }))
            status.quad_output = sizes;
    }
    status.calibration = json_text(json_member(calibration, "status"));
    status.consensus_unavailable = stats::flag(calibration, "consensus_unavailable");
    status.full_crop = json_text(json_member(calibration, "active_method")) == "Full crop search";
    const auto support = json_member(snapshot, "support");
    status.report_busy = parse_number(json_member(support, "busy")) != 0;
    status.report_zip = json_text(json_member(support, "zip"));
    if (const auto numbers = json_member(snapshot, "performance_overlay"); !numbers.empty()) status.performance = read_performance(numbers);
    status.upscaling_stats = upscaling_stats(snapshot);
    status.frame_gen_stats = frame_gen_stats(snapshot);
    status.dlss5_stats = dlss5_stats(snapshot);
    if (details) status.details = detailed_stats(snapshot);
    // The same parser as the settings file, so unknown keys are dropped.
    status.settings = settings_values(Settings{});
    for (auto& [key, value] : status.settings)
        if (const auto raw = json_member(settings, key); !raw.empty()) value = parse_number(raw);
    return status;
}
}
