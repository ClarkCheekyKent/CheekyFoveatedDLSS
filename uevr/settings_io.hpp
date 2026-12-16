#pragma once
#include "settings.hpp"
#include <filesystem>
#include <string>
#include <string_view>

namespace cheeky::foveated_dlss {
// Same keys as the ReShade add-on, independent of either host's UI API.
bool set_named_setting(Settings&, std::string_view key, std::string_view value);
std::string serialize_settings(const Settings&);
bool read_settings_file(const std::filesystem::path&, Settings&, std::string& error);
bool write_settings_file(const std::filesystem::path&, const Settings&, std::string& error);
std::string json_escape(std::string_view);
std::string settings_json(const Settings&);
std::string_view setting_group(std::string_view key);
bool reset_settings_group(Settings&, std::string_view group);
std::string setting_groups_json();
#ifdef CHEEKY_DEBUG_CONTROLS
inline constexpr bool debug_controls = true;
#else
inline constexpr bool debug_controls = false;
#endif
// Offered only by builds with debug_controls. UEVR and ReShade have their own
// menus and are not affected.
bool debug_only_setting(std::string_view key);
// For settings read from a file: puts everything this build has no control for
// back to its default, so a forgotten value cannot keep acting unseen.
void drop_hidden_settings(Settings&);
}
