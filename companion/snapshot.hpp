#pragma once
// Reads the few parts of the runtime's status JSON that the companion shows.
#include "client.hpp"
#include "pages.hpp"
#include "../shared/performance_numbers.hpp"
#include <charconv>
#include <initializer_list>
#include <optional>

namespace cheeky::companion {
// The raw text after "key": in this object, not in nested ones. Empty when absent.
inline std::string_view json_member(std::string_view object, std::string_view key) {
    std::size_t i = object.find('{');
    const auto skip_string = [&] { for (++i; i < object.size() && object[i] != '"'; ++i) if (object[i] == '\\') ++i; };
    if (i == object.npos) return {};
    for (++i; i < object.size();) {
        while (i < object.size() && (object[i] == ',' || object[i] == ' ')) ++i;
        if (i >= object.size() || object[i] != '"') return {};
        const auto name = i + 1;
        skip_string();
        if (i >= object.size()) return {};
        const bool found = object.substr(name, i - name) == key;
        if (++i >= object.size() || object[i] != ':') return {};
        const auto begin = ++i;
        for (int depth = 0; i < object.size(); ++i) {
            const char c = object[i];
            if (c == '"') skip_string();
            else if (c == '{' || c == '[') ++depth;
            else if ((c == '}' || c == ']') && depth-- == 0) break;
            else if (c == ',' && depth == 0) break;
        }
        if (i > object.size()) return {};
        if (found) return object.substr(begin, i - begin);
        if (i < object.size() && object[i] != ',') return {};
    }
    return {};
}
// The objects of an array, in order.
inline std::vector<std::string_view> json_objects(std::string_view array) {
    std::vector<std::string_view> objects;
    std::size_t start{};
    int depth{};
    bool quoted{};
    for (std::size_t i = 0; i < array.size(); ++i) {
        const char c = array[i];
        if (quoted) { if (c == '\\') ++i; else quoted = c != '"'; }
        else if (c == '"') quoted = true;
        else if (c == '{') { if (!depth++) start = i; }
        else if (c == '}' && depth > 0 && !--depth) objects.push_back(array.substr(start, i + 1 - start));
    }
    return objects;
}
inline std::string json_text(std::string_view raw) {
    if (raw.size() < 2 || raw.front() != '"') return {};
    std::string text;
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 2 >= raw.size()) { text += raw[i]; continue; }
        const char c = raw[++i];
        if (c == 'u') { text += ' '; i += 4; } // Only control characters are written this way.
        else text += c == 'n' || c == 't' || c == 'r' ? ' ' : c;
    }
    return text;
}
inline double parse_number(std::string_view raw) {
    if (raw == "true") return 1;
    double value{};
    std::from_chars(raw.data(), raw.data() + raw.size(), value);
    return value;
}
inline Values settings_values(const Settings& settings) {
    Values values;
    std::istringstream lines(foveated_dlss::serialize_settings(settings));
    std::string line;
    while (std::getline(lines, line))
        if (const auto split = line.find('='); split != line.npos) values[line.substr(0, split)] = parse_number(std::string_view(line).substr(split + 1));
    values["PreviewGazeFallback"] = settings.preview_gaze_fallback; // Kept only while the game runs.
    return values;
}

enum class Seen : DWORD { unknown, no, yes };
// One of the views of a game that draws a wide and a center view per eye.
struct QuadView { int number{}, role{}; std::string name, id, generation; };
struct Status {
    bool running{}, reachable{}, ready{}, detached{}; // detached: turned off in UEVR's menu.
    double game_fps{}, headset_fps{};
    std::string message, frame_gen, dlss5, game_dlss;
    Values settings;
    Seen ray_reconstruction{}, dx11{}, hdr{};
    bool quad{}, quad_fg{}, full_crop{}; // As in pages.hpp, namespace fact.
    std::string quad_session, quad_state, calibration;
    std::vector<QuadView> views;
    std::optional<cheeky::performance_card::Numbers> performance; // While Diagnostics is open.
    bool report_busy{};
    std::string report_zip;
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
inline Status read_status(std::string_view snapshot) {
    Status status;
    status.running = true;
    status.detached = json_member(snapshot, "attached") == "false";
    status.reachable = !json_member(snapshot, "protocol").empty() && !status.detached;
    status.ready = json_member(snapshot, "ready") == "true";
    status.message = json_text(json_member(snapshot, "message"));
    status.dlss5 = json_text(json_member(snapshot, "nr"));
    status.game_dlss = json_text(json_member(json_member(snapshot, "game_dlss"), "state"));
    const auto fg = json_member(snapshot, "fg"), cadence = json_member(fg, "cadence");
    status.frame_gen = json_text(json_member(fg, "state"));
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
    status.calibration = json_text(json_member(calibration, "status"));
    status.full_crop = json_text(json_member(calibration, "active_method")) == "Full crop search";
    const auto support = json_member(snapshot, "support");
    status.report_busy = parse_number(json_member(support, "busy")) != 0;
    status.report_zip = json_text(json_member(support, "zip"));
    if (const auto numbers = json_member(snapshot, "performance_overlay"); !numbers.empty()) status.performance = read_performance(numbers);
    // The same parser as the settings file, so unknown keys are dropped.
    const auto settings = json_member(snapshot, "settings");
    status.settings = settings_values(Settings{});
    for (auto& [key, value] : status.settings)
        if (const auto raw = json_member(settings, key); !raw.empty()) value = parse_number(raw);
    return status;
}
}
