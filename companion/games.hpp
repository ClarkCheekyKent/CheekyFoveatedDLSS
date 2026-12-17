#pragma once
// The companion's game list, and where games find NVIDIA's files.
#include "client.hpp"
#include "../src/runtime_search.hpp"
#include <set>
#include <tlhelp32.h>
#pragma comment(lib, "version.lib")

namespace cheeky::companion {
struct Game {
    std::wstring executable; // Lowercase file name, which identifies it.
    std::wstring name;
    bool enabled{};
    DWORD pid{}; // 0: not running with Cheeky.
    std::filesystem::path path; // Empty when never seen.
    std::filesystem::path uevr; // UEVR's folder for it, when UEVR starts Cheeky there.
};

inline std::wstring version_text(const std::filesystem::path& file, const wchar_t* field) {
    DWORD ignored{};
    const auto size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
    std::vector<BYTE> data(size);
    struct { WORD language, codepage; }* translation{};
    UINT length{};
    if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &length) || length < sizeof(*translation)) return {};
    wchar_t query[128]{};
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", translation->language, translation->codepage, field);
    wchar_t* text{};
    if (!VerQueryValueW(data.data(), query, reinterpret_cast<void**>(&text), &length) || !length) return {};
    std::wstring result(text, wcsnlen(text, length));
    result.erase(0, result.find_first_not_of(L' '));
    result.erase(result.find_last_not_of(L' ') + 1);
    return result;
}
// UEVR's own folder for a game, whether or not Cheeky is in it.
inline std::filesystem::path uevr_folder(const std::wstring& executable) {
    std::wstring roaming(32768, L'\0');
    roaming.resize(std::min<std::size_t>(GetEnvironmentVariableW(L"APPDATA", roaming.data(), static_cast<DWORD>(roaming.size())), roaming.size() - 1));
    return roaming.empty() ? std::filesystem::path{} : std::filesystem::path(roaming) / L"UnrealVRMod" / std::filesystem::path(executable).stem();
}
// The names of all running programs, in lower case.
inline std::set<std::wstring> running_programs() {
    std::set<std::wstring> names;
    const Handle list(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{sizeof(entry)};
    if (list) for (BOOL more = Process32FirstW(list.value, &entry); more; more = Process32NextW(list.value, &entry)) names.insert(lower(entry.szExeFile));
    return names;
}
using FileVersion = std::array<unsigned, 4>; // All 0: unknown.
inline FileVersion file_version(const std::filesystem::path& file) {
    DWORD ignored{};
    const auto size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
    std::vector<BYTE> data(size);
    VS_FIXEDFILEINFO* info{};
    UINT length{};
    if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || length < sizeof(*info)) return {};
    return {HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS)};
}
// "310.9.16"
inline std::wstring version_name(const FileVersion& version) {
    auto text = std::to_wstring(version[0]) + L"." + std::to_wstring(version[1]) + L"." + std::to_wstring(version[2]);
    return version[3] ? text + L"." + std::to_wstring(version[3]) : text;
}
// "AssettoCorsaRally-Win64-Shipping" -> "Assetto Corsa Rally"
inline std::wstring readable_name(std::wstring stem) {
    if (const auto tail = lower(stem).find(L"-win64-shipping"); tail != stem.npos) stem.resize(tail);
    std::wstring out;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const bool separator = stem[i] == L'_' || stem[i] == L' ';
        const bool year = i && iswdigit(stem[i]) && !iswdigit(stem[i - 1]) && stem.size() - i >= 4 && iswdigit(stem[i + 3]);
        if ((separator || year || (i && iswupper(stem[i]) && iswlower(stem[i - 1]))) && !out.empty() && out.back() != L' ') out += L' ';
        if (!separator) out += stem[i];
    }
    return out;
}
// What the game list shows large: "Zero Caliber 2" -> "ZC2", "dirtrally2" -> "DIRT2", "LMUltimate" -> "LMU".
inline std::wstring short_code(const std::wstring& name) {
    std::vector<std::wstring> words(1);
    for (const auto c : name) {
        if (iswalnum(c)) words.back() += c;
        else if (!words.back().empty() && c != L'\'' && c != L'\x2019') words.emplace_back();
    }
    if (words.back().empty()) words.pop_back();
    if (words.empty()) return L"?";
    std::wstring code;
    if (words.size() == 1) {
        const auto& word = words.front();
        std::size_t capitals{}, digits = word.size();
        while (capitals < word.size() && iswupper(word[capitals])) ++capitals;
        while (digits && iswdigit(word[digits - 1])) --digits;
        code = word.substr(0, std::min<std::size_t>(capitals > 1 ? capitals : 4, digits ? digits : 4));
        if (digits) code += word.substr(digits).substr(0, 2);
    } else for (const auto& word : words) // A year keeps its last two digits.
        code += iswdigit(word.front()) ? word.substr(word.size() > 2 ? word.size() - 2 : 0) : word.substr(0, 1);
    code.resize(std::min<std::size_t>(code.size(), 5));
    for (auto& c : code) c = static_cast<wchar_t>(towupper(c));
    return code;
}
// <library>\steamapps\common\<folder>, when the file is in one.
inline std::filesystem::path steam_folder(const std::filesystem::path& executable) {
    auto folder = executable.parent_path();
    while (folder.has_relative_path() && lower(folder.parent_path().filename().wstring()) != L"common") folder = folder.parent_path();
    return lower(folder.parent_path().parent_path().filename().wstring()) == L"steamapps" ? folder : std::filesystem::path{};
}
// An attribute in the MicrosoftGame.Config that comes with each Xbox app game. Empty when there is none.
inline std::wstring xbox_config(const std::filesystem::path& folder, std::string_view element, std::string_view attribute) {
    std::ifstream file(folder / L"MicrosoftGame.Config", std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    const auto start = text.find("<" + std::string(element) + " ");
    if (start == text.npos) return {};
    const auto tag = text.substr(start, text.find('>', start) - start), name = " " + std::string(attribute) + "=\"";
    const auto at = tag.find(name);
    const auto end = at == tag.npos ? at : tag.find('"', at + name.size());
    if (end == tag.npos) return {};
    const auto value = tag.substr(at + name.size(), end - at - name.size());
    return std::filesystem::path(std::u8string(value.begin(), value.end())).wstring();
}
inline std::wstring display_name(const std::wstring& executable) {
    const auto path = known_path(executable);
    // Windows does not let other programs read these, so their own name is not available.
    if (!path.empty())
        if (const auto name = xbox_config(path.parent_path(), "ShellVisuals", "DefaultDisplayName"); !name.empty() && !lower(name).starts_with(L"ms-resource:") && name.find(L'&') == name.npos) return name;
    if (!path.empty())
        for (const auto* field : {L"ProductName", L"FileDescription"})
            // Engines often leave a placeholder here.
            if (const auto name = version_text(path, field); name.size() > 2 && name.size() < 48 && lower(name) != L"unreal engine" &&
                lower(name) != L"bootstrappackagedgame" && !lower(name).ends_with(L".exe")) {
                // "ZeroCaliber_2" is the project's name; Steam's folder often has the game's.
                const auto folder = steam_folder(path).filename().wstring();
                return name.find(L' ') == name.npos && folder.find(L' ') != folder.npos ? folder : name;
            }
    return readable_name((path.empty() ? std::filesystem::path(executable) : path).stem().wstring());
}
// Those UEVR last started Cheeky in.
inline std::vector<std::wstring> uevr_games() {
    std::vector<std::wstring> games;
    Key key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, uevr_key, 0, KEY_READ, &key.value) != ERROR_SUCCESS) return games;
    std::vector<wchar_t> name(16384);
    for (DWORD i = 0;; ++i) {
        auto length = static_cast<DWORD>(name.size());
        const auto result = RegEnumValueW(key.value, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (result == ERROR_NO_MORE_ITEMS) return games;
        if (result != ERROR_SUCCESS && result != ERROR_MORE_DATA) return games;
        if (const std::wstring game(name.data(), length); valid_executable_name(game) && !uevr_profile(game).empty()) games.push_back(game);
    }
}
// Taken off the list by the user. Their settings stay.
inline constexpr wchar_t removed_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Removed";
inline bool is_removed(const std::wstring& executable) {
    return RegGetValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str(), RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}
inline void set_removed(const std::wstring& executable, bool removed) {
    const DWORD value = 1;
    if (removed) RegSetKeyValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str(), REG_DWORD, &value, sizeof(value));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str());
}
// Off first, so a game that stays on also stays on the list.
inline bool remove_game(const std::wstring& executable) {
    const auto profile = uevr_profile(executable);
    if (!set_opted_in(executable, false) || (uevr_enabled(profile) && !set_uevr_enabled(profile, false))) return false;
    set_removed(executable, true);
    return is_removed(executable);
}
// Enabled and running games, and any with saved settings. `kept` adds those
// listed earlier in this session, so turning a game off does not remove it.
inline std::vector<Game> list_games(const std::vector<std::wstring>& kept) {
    std::vector<Game> games;
    const auto add = [&](const std::wstring& executable) -> Game& {
        const auto name = lower(executable);
        for (auto& game : games) if (game.executable == name) return game;
        const auto profile = uevr_profile(name);
        return games.emplace_back(Game{name, display_name(executable), profile.empty() ? opted_in(name) : uevr_enabled(profile), 0, known_path(name), profile});
    };
    for (const auto& running : running_games()) {
        remember_path(running.executable);
        add(running.executable.filename().wstring()).pid = running.pid;
    }
    std::error_code error;
    const auto root = config_directory(L"any.exe").parent_path();
    if (!root.empty())
        for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error))
            if (std::error_code ignored; std::filesystem::exists(entry->path() / L"CheekyFoveatedDLSS.ini", ignored))
                add(entry->path().filename().wstring() + L".exe");
    for (const auto& name : enabled_games()) add(name);
    for (const auto& name : uevr_games()) add(name);
    for (const auto& name : kept) add(name);
    std::erase_if(games, [](const Game& game) {
        if (!is_removed(game.executable)) return false;
        if (game.enabled) set_removed(game.executable, false); // Turned on again elsewhere, as in UEVR's menu.
        return !game.enabled;
    });
    std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) {
        return (a.pid != 0) != (b.pid != 0) ? a.pid != 0 : CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return games;
}

// ---- NVIDIA's files ----
// For DLSS 5 and for frame generation.
inline constexpr wchar_t nr_file[] = L"nvngx_dlssnr.dll", fg_file[] = L"nvngx_dlssg.dll";
// The folder of the layer that games load, which is where its host looks. Also
// while it is turned off, unless another copy is on.
inline std::filesystem::path layer_directory() {
    std::filesystem::path found;
    for (const auto& layer : listed_layers()) {
        if (!is_cheeky_layer(layer.manifest)) continue;
        if (layer.enabled) return layer.manifest.parent_path();
        if (found.empty()) found = layer.manifest.parent_path();
    }
    return found;
}
// One copy of each for all games, which the app downloads.
inline std::filesystem::path shared_directory() { return foveated_dlss::shared_runtime_directory().data(); }
// The DLSS 5 file a game loads, in the order load_nr_runtime_module searches. Beside
// Cheeky is the host's folder, or the UEVR plugin's. Any may be empty.
inline std::filesystem::path find_nr(const std::filesystem::path& shared, const std::filesystem::path& layer, const std::filesystem::path& program, const std::filesystem::path& plugin = {}) {
    std::error_code error;
    const auto host = layer.empty() ? layer : layer / L"Host";
    for (const auto& directory : {shared, plugin.empty() ? host : plugin, layer, host, program.parent_path()})
        if (!directory.empty() && std::filesystem::is_regular_file(directory / nr_file, error)) return directory / nr_file;
    return {};
}
}
