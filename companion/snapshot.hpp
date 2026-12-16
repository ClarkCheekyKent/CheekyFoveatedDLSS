#pragma once
// Reads the few parts of the runtime's status JSON that the companion shows.
#include "client.hpp"
#include "pages.hpp"
#include <charconv>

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
    return values;
}

struct Status {
    bool running{}, reachable{}, ready{};
    double game_fps{}, headset_fps{};
    std::string message, frame_gen, dlss5, game_dlss;
    Values settings;
};
inline Status read_status(std::string_view snapshot) {
    Status status;
    status.running = true;
    status.reachable = !json_member(snapshot, "protocol").empty();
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
    // The same parser as the settings file, so unknown keys are dropped.
    const auto settings = json_member(snapshot, "settings");
    status.settings = settings_values(Settings{});
    for (auto& [key, value] : status.settings)
        if (const auto raw = json_member(settings, key); !raw.empty()) value = parse_number(raw);
    return status;
}
}
