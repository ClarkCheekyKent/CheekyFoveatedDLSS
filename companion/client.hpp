#pragma once
// Settings access for programs outside the game: through the pipe while the
// game runs, otherwise in its settings file, which the game reads at launch.
#include "../shared/companion.hpp"
#include "../uevr/settings_io.hpp"
#include <mutex>
#include <sstream>

namespace cheeky::companion {
using foveated_dlss::Settings;

inline std::wstring wide(std::string_view text) {
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

inline bool same_game(const std::filesystem::path& a, const std::filesystem::path& b) {
    return lower(a.stem().wstring()) == lower(b.stem().wstring());
}
inline std::filesystem::path settings_file(const std::filesystem::path& executable) {
    const auto directory = config_directory(executable);
    return directory.empty() ? directory : directory / L"CheekyFoveatedDLSS.ini";
}
// The same limits the game applies, so a closed game shows what it will use.
inline Settings within_limits(const Settings& settings) {
    static std::mutex mutex; // These functions share one process-wide copy.
    std::lock_guard lock(mutex);
    foveated_dlss::update_settings(settings);
    return foveated_dlss::configured_settings();
}
// Defaults when the game has never saved any.
inline bool load_settings(const std::filesystem::path& executable, Settings& settings, std::string& error) {
    settings = Settings{};
    const auto uevr = uevr_profile(executable);
    carry_over_settings(executable, uevr);
    const auto file = settings_file(executable);
    if (file.empty()) { error = "No settings folder"; return false; }
    std::error_code ignored;
    if (std::filesystem::exists(file, ignored) && !foveated_dlss::read_settings_file(file, settings, error)) return false;
    if (uevr.empty()) foveated_dlss::drop_hidden_settings(settings); // As the game does at launch.
    settings = within_limits(settings);
    return true;
}
inline bool save_settings(const std::filesystem::path& executable, const Settings& settings, std::string& message) {
    const auto file = settings_file(executable);
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) { message = "Cannot create the settings folder"; return false; }
    if (!foveated_dlss::write_settings_file(file, within_limits(settings), message)) return false;
    message = "Saved for the next launch";
    return true;
}
// changes is newline-separated Name=value pairs, applied all or none.
inline bool change_settings(const std::filesystem::path& executable, const std::string& changes, std::string& message) {
    for (const auto& game : running_games())
        if (same_game(game.executable, executable))
            return send_request(game.pid, "1\n1\nset\n" + changes, message);
    Settings settings;
    if (!load_settings(executable, settings, message)) return false;
    std::istringstream lines(changes);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.empty()) continue;
        const auto split = line.find('=');
        if (split == line.npos || line.starts_with("EyeCalibrationLearned") ||
            !foveated_dlss::set_named_setting(settings, std::string_view(line).substr(0, split), std::string_view(line).substr(split + 1))) {
            message = "Invalid setting: " + line;
            return false;
        }
    }
    return save_settings(executable, settings, message);
}
// One of the runtime's commands; see CheekyRuntime_Command. Only the resets
// ("defaults_" and a settings group) also work while the game is closed.
inline bool send_command(const std::filesystem::path& executable, const std::string& command, const std::string& payload, std::string& message) {
    for (const auto& game : running_games())
        if (same_game(game.executable, executable))
            return send_request(game.pid, "1\n1\n" + command + '\n' + payload, message);
    constexpr std::string_view reset = "defaults_";
    if (!command.starts_with(reset)) { message = "Start the game first"; return false; }
    Settings settings;
    if (!load_settings(executable, settings, message)) return false;
    if (!foveated_dlss::reset_settings_group(settings, std::string_view(command).substr(reset.size()))) { message = "Unknown settings group"; return false; }
    return save_settings(executable, settings, message);
}
}
