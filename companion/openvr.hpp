#pragma once
// SteamVR games. Cheeky's layer only loads in OpenXR games, so one that uses
// SteamVR's openvr_api.dll needs OpenComposite in its place, which turns the
// game's calls into OpenXR ones. The game's own file stays beside it as _bak.
#include "nvidia_files.hpp"
#include <charconv>
#include <cstring>

namespace cheeky::companion {
inline constexpr wchar_t openvr_file[] = L"openvr_api.dll";
struct OpenVr {
    std::vector<std::filesystem::path> copies; // The game's own places for it, 64-bit. Not those of other mods.
    bool game{};                               // The program uses them.
    bool openxr{};                             // It knows OpenXR too. Unreal Engine 4 still tries SteamVR first.
    bool libovr{};                             // The program uses the native Oculus runtime.
    // The rest is read again each time.
    bool original{}, installed{}, can_roll_back{};
    bool works{};                              // Played another way: with UEVR, or seen on OpenXR without SteamVR.
    bool seen{};                               // SteamVR has a log of the program.
    bool managed{};                            // Sim-QVFR put its own in place, and brings OpenComposite along.
    bool other{};                              // The installed OpenComposite is not Cheeky's build.
    FileVersion version{};                     // Of Cheeky's build, if it is a release.
    bool has_opencomposite_target() const { return original && !installed && !managed; }
    bool needs_opencomposite() const { return (game || seen) && original && !works && !managed; }
    bool offers_opencomposite(bool folder_only) const {
        return folder_only ? has_opencomposite_target() && !works : needs_opencomposite();
    }
    bool prompt_for_opencomposite(bool folder_only, bool prefer_openxr) const {
        return !prefer_openxr && offers_opencomposite(folder_only);
    }
    bool only_steamvr() const { return game && !openxr; }
    bool can_install_native_vr() const {
        // A SteamVR run establishes the native route even when an OpenXR loader ships alongside it.
        return !works && !installed && !managed && (seen || (!openxr && ((game && original) || libovr)));
    }
    bool operator==(const OpenVr&) const = default;
};

inline constexpr wchar_t openxr_launch_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\OpenXRLaunch";
inline std::wstring openxr_launch_id(const Game& game) {
    return game.store_target.empty() ? lower(game.executable) : store_selection(game.store_target);
}
inline bool prefers_openxr_launch(const Game& game) {
    const auto id = openxr_launch_id(game);
    DWORD value{}, bytes = sizeof(value);
    return !id.empty() && RegGetValueW(HKEY_CURRENT_USER, openxr_launch_key, id.c_str(), RRF_RT_REG_DWORD,
        nullptr, &value, &bytes) == ERROR_SUCCESS && value != 0;
}
inline bool remember_openxr_launch(const Game& game) {
    const auto id = openxr_launch_id(game);
    const DWORD value = 1;
    return !id.empty() && RegSetKeyValueW(HKEY_CURRENT_USER, openxr_launch_key, id.c_str(), REG_DWORD,
        &value, sizeof(value)) == ERROR_SUCCESS;
}

// The numbers at the start of "v0.7.0" or "0.8.0.1-beta". All 0 without any.
inline FileVersion parse_version(std::string_view text) {
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    FileVersion version{};
    for (auto& number : version) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
        if (error != std::errc{}) return {};
        text.remove_prefix(end - text.data());
        if (text.size() < 2 || text.front() != '.' || text[1] < '0' || text[1] > '9') break;
        text.remove_prefix(1);
    }
    return version;
}
inline std::string read_file(const std::filesystem::path& file) {
    std::error_code error;
    if (const auto size = std::filesystem::file_size(file, error); error || size > 64U << 20) return {};
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
inline std::string sha256(const std::string& data) { return sha256(std::span(reinterpret_cast<const BYTE*>(data.data()), data.size())); }
inline bool is_x64(std::string_view program) {
    IMAGE_DOS_HEADER dos{};
    if (program.size() < sizeof(dos)) return false;
    std::memcpy(&dos, program.data(), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) return false;
    WORD machine{};
    const auto at = static_cast<std::size_t>(dos.e_lfanew) + 4; // After "PE\0\0".
    if (at + sizeof(machine) > program.size()) return false;
    std::memcpy(&machine, program.data() + at, sizeof(machine));
    return machine == IMAGE_FILE_MACHINE_AMD64;
}
inline bool is_x64_file(const std::filesystem::path& file) {
    std::string start(4096, '\0');
    std::ifstream in(file, std::ios::binary);
    in.read(start.data(), static_cast<std::streamsize>(start.size()));
    start.resize(static_cast<std::size_t>(in.gcount()));
    return is_x64(start);
}
// Any build of it: unlike Valve's file, it starts OpenXR. Neither has version information, and not all of Valve's are signed.
inline bool is_opencomposite(std::string_view library) {
    return is_x64(library) && (library.find("xrCreateInstance") != library.npos || library.find("OpenComposite") != library.npos || library.find("OpenOVR") != library.npos);
}
// Which of these names a program has in it, as plain or wide text. Programs can be very large.
inline std::vector<bool> names_in(const std::filesystem::path& program, std::initializer_list<std::string_view> names) {
    std::vector<std::string> wide_names;
    for (const auto name : names) { auto& text = wide_names.emplace_back(); for (const char c : name) { text += c; text += '\0'; } }
    std::vector<bool> found(names.size());
    std::ifstream in(program, std::ios::binary);
    constexpr std::size_t part = 4U << 20, overlap = 256;
    std::string text, next(part, '\0');
    while (in.read(next.data(), part), in.gcount() > 0) {
        text.erase(0, text.size() - std::min(text.size(), overlap));
        text.append(next.data(), static_cast<std::size_t>(in.gcount()));
        for (std::size_t i = 0; i < names.size(); ++i) found[i] = found[i] || text.find(names.begin()[i]) != text.npos || text.find(wide_names[i]) != text.npos;
    }
    return found;
}
inline bool is_openxr_file(const std::wstring& lowered) { return lowered == L"openxr_loader.dll" || lowered == L"openxr-loader.dll" || lowered == L"unityopenxr.dll"; }
// Not one that a mod keeps for itself. Sim-QVFR puts its own in place and manages it.
inline bool is_game_openvr(const std::filesystem::path& file, const std::filesystem::path& folder) {
    std::error_code error;
    return lower(file.lexically_relative(folder).wstring()).find(L"backup") == std::wstring::npos && !std::filesystem::exists(file.parent_path() / L"qvfr", error) && is_x64_file(file);
}
inline void add_openvr(OpenVr& vr, const std::filesystem::path& file, const std::filesystem::path& folder) {
    std::error_code error;
    if (std::filesystem::exists(file.parent_path() / L"qvfr", error)) vr.managed = true;
    else if (std::find(vr.copies.begin(), vr.copies.end(), file) == vr.copies.end() && is_game_openvr(file, folder)) vr.copies.push_back(file);
}
// Where games keep it. Looked at first, as the search of a very large game can end early.
inline void add_usual_openvr(OpenVr& vr, const std::filesystem::path& folder, const std::filesystem::path& beside) {
    std::error_code error;
    for (const auto& place : {beside, folder, folder / L"x64", folder / L"system" / L"x64", folder / L"bin" / L"x64", folder / L"bin" / L"win64"}) {
        const auto file = place / openvr_file;
        if (!place.empty() && std::filesystem::is_regular_file(file, error)) add_openvr(vr, file, folder);
    }
}
// Flat games can have the file too, but then their program does not mention it.
// Unity's program is only a stub, and its plugins are in a folder named after it.
inline void read_program(OpenVr& vr, const std::filesystem::path& program) {
    vr.game = false;
    vr.libovr = false;
    if (!is_x64_file(program)) return;
    const auto data = lower((program.parent_path() / (program.stem().wstring() + L"_Data")).wstring()) + L'\\';
    vr.game = std::any_of(vr.copies.begin(), vr.copies.end(), [&](const auto& file) { return lower(file.wstring()).starts_with(data); });
    const auto found = names_in(program, {"openvr_api", "openxr_loader", "xrNegotiateLoaderRuntimeInterface", "LibOVRRT64", "ovr_Initialize"});
    vr.game = vr.game || (!vr.copies.empty() && found[0]);
    vr.openxr = vr.openxr || found[1] || found[2];
    vr.libovr = found[3] || found[4];
}
// When SteamVR last started in the program, by the log that it writes for each. 0: never.
inline std::uint64_t steamvr_time(const std::filesystem::path& logs, const std::filesystem::path& program) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (logs.empty() || !GetFileAttributesExW((logs / (L"vrclient_" + program.stem().wstring() + L".txt")).c_str(), GetFileExInfoStandard, &data)) return 0;
    return std::uint64_t{data.ftLastWriteTime.dwHighDateTime} << 32 | data.ftLastWriteTime.dwLowDateTime;
}
inline std::filesystem::path steam_logs() {
    const auto steam = registry_text(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    return steam.empty() ? std::filesystem::path{} : std::filesystem::path(steam) / L"logs";
}

// ---- Cheeky's builds of OpenComposite ----
// Known only by the SHA-256 of its releases.
struct Build {
    FileVersion version{};
    std::string sha256;
    bool operator==(const Build&) const = default;
};
using Builds = std::vector<Build>;
inline const Build* find_build(const Builds& builds, const std::string& hash) {
    const auto found = std::find_if(builds.begin(), builds.end(), [&](const Build& build) { return build.sha256 == hash; });
    return found == builds.end() ? nullptr : &*found;
}
// All releases that GitHub listed so far, as "0.1.0 <SHA-256>|...". The first one is known without asking.
inline constexpr wchar_t builds_key[] = L"Software\\CheekyFoveatedDLSS\\Companion", builds_value[] = L"OpenCompositeBuilds";
inline Builds known_builds() {
    Builds builds{{{0, 1, 0, 0}, "149ca2d29c312345e821876592ec286cd0c2b956a4fc79283908f8efedc00d61"}};
    std::string text; // Only digits, points and letters.
    for (const auto c : registry_text(HKEY_CURRENT_USER, builds_key, builds_value)) text += static_cast<char>(c);
    for (std::size_t at = 0, to; at < text.size(); at = to + 1) {
        to = std::min(text.find('|', at), text.size());
        const auto part = text.substr(at, to - at);
        if (const auto space = part.find(' '); space != part.npos && !find_build(builds, part.substr(space + 1))) builds.push_back({parse_version(part), part.substr(space + 1)});
    }
    return builds;
}
// Keeps those that are no longer listed: a game can still have one.
inline void remember_builds(const Builds& listed) {
    auto builds = known_builds();
    for (const auto& build : listed) if (!find_build(builds, build.sha256)) builds.push_back(build);
    std::wstring text;
    for (const auto& build : builds) text += (text.empty() ? L"" : L"|") + version_name(build.version) + L' ' + std::wstring(build.sha256.begin(), build.sha256.end());
    RegSetKeyValueW(HKEY_CURRENT_USER, builds_key, builds_value, REG_SZ, text.c_str(), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
}
inline std::filesystem::path backup_of(const std::filesystem::path& file) { return file.wstring() + L"_bak"; }
inline std::filesystem::path other_build_of(const std::filesystem::path& file) { return file.wstring() + L"_opencomposite"; }
inline bool is_original(const std::filesystem::path& file) { const auto data = read_file(file); return is_x64(data) && !is_opencomposite(data); }
// `switched`: this app put its build in place of another one, so that is what rolling back restores.
inline void read_openvr(OpenVr& vr, const Builds& builds, bool switched) {
    vr.original = vr.installed = vr.can_roll_back = vr.other = false;
    vr.version = {};
    for (const auto& file : vr.copies) {
        const auto data = read_file(file);
        if (data.empty()) continue;
        if (!is_opencomposite(data)) { vr.original = true; continue; }
        vr.installed = true;
        vr.can_roll_back |= is_original(backup_of(file)) || (switched && is_opencomposite(read_file(other_build_of(file))));
        if (const auto* build = find_build(builds, sha256(data))) vr.version = build->version;
        else vr.other = true;
    }
}

// ---- Changing a game ----
// All or nothing: without keep(), everything goes back to where it was.
class FileMoves {
public:
    ~FileMoves() {
        if (kept_) return;
        for (const auto& file : copies_) DeleteFileW(file.c_str());
        for (auto move = moves_.rbegin(); move != moves_.rend(); ++move) MoveFileExW(move->second.c_str(), move->first.c_str(), 0); // Never over a file.
    }
    bool move(const std::filesystem::path& from, const std::filesystem::path& to) {
        if (!MoveFileExW(from.c_str(), to.c_str(), 0)) return false;
        moves_.emplace_back(from, to);
        return true;
    }
    // Only to a place that is free after a move.
    bool copy(const std::filesystem::path& from, const std::filesystem::path& to) {
        std::error_code error;
        if (std::filesystem::exists(to, error)) { SetLastError(ERROR_FILE_EXISTS); return false; }
        copies_.push_back(to);
        return CopyFileW(from.c_str(), to.c_str(), TRUE) != 0;
    }
    void keep() { kept_ = true; }

private:
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves_;
    std::vector<std::filesystem::path> copies_;
    bool kept_{};
};
inline DWORD last_error() { const auto code = GetLastError(); return code ? code : ERROR_GEN_FAILURE; }
inline std::filesystem::path free_name(const std::filesystem::path& file) {
    std::error_code error;
    auto name = file;
    for (int i = 2; std::filesystem::exists(name, error); ++i) name = file.wstring() + std::to_wstring(i);
    return name;
}
// Another build of OpenComposite, which the user put there, is only replaced to
// switch from it. `builds` are Cheeky's releases, which can always be downloaded again.
inline DWORD install_opencomposite(const std::vector<std::filesystem::path>& copies, const std::filesystem::path& source, const Builds& builds, bool switching) {
    const auto wanted = read_file(source);
    if (!is_opencomposite(wanted)) return ERROR_BAD_EXE_FORMAT;
    FileMoves moves;
    std::vector<std::filesystem::path> spare;
    for (const auto& file : copies) {
        const auto data = read_file(file);
        if (data.empty() || data == wanted) continue;
        const bool composite = is_opencomposite(data), replaced = composite && find_build(builds, sha256(data));
        if (composite && !replaced && !switching) continue;
        std::error_code error;
        auto aside = composite ? other_build_of(file) : backup_of(file);
        if (replaced || read_file(aside) == data) { aside = free_name(file.wstring() + L"_old"); spare.push_back(aside); } // Nothing is lost with it.
        else if (std::filesystem::exists(aside, error) && !moves.move(aside, free_name(aside))) return last_error();
        if (!moves.move(file, aside) || !moves.copy(source, file)) return last_error();
    }
    moves.keep();
    for (const auto& file : spare) DeleteFileW(file.c_str());
    return ERROR_SUCCESS;
}
inline DWORD roll_back_opencomposite(const std::vector<std::filesystem::path>& copies, const Builds& builds, bool switched) {
    FileMoves moves;
    std::vector<std::filesystem::path> spare;
    for (const auto& file : copies) {
        const auto data = read_file(file);
        if (!is_opencomposite(data)) continue;
        const auto before = switched && is_opencomposite(read_file(other_build_of(file))) ? other_build_of(file) : backup_of(file);
        if (before == backup_of(file) && !is_original(before)) continue;
        const bool installed = find_build(builds, sha256(data)); // Any other build stays.
        const auto aside = free_name(installed ? file.wstring() + L"_old" : other_build_of(file).wstring());
        if (!moves.move(file, aside) || !moves.move(before, file)) return last_error();
        if (installed) spare.push_back(aside);
    }
    moves.keep();
    for (const auto& file : spare) DeleteFileW(file.c_str());
    return ERROR_SUCCESS;
}
}
