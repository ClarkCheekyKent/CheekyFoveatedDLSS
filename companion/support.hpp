#pragma once
// The companion's Diagnostics page without its window: what is wrong with a game's
// setup, and the support ZIP, which also works while the game is closed.
#include "launch.hpp"
#include "snapshot.hpp"
#include "uevr_scan.hpp"
#include "../shared/version.h"
#include "../src/support_zip.hpp"
#include <shellapi.h>
#include <ctime>
#include <fstream>
#include <iterator>
#include <winevt.h>
#pragma comment(lib, "wevtapi.lib")

namespace cheeky::companion {
using foveated_dlss::SupportFile;

inline std::string narrow(std::wstring_view text) {
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}
// The end of a file, which another program may be writing.
inline std::string file_tail(const std::filesystem::path& file, std::uint64_t limit) {
    const Handle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER size{};
    if (!handle || !GetFileSizeEx(handle.value, &size)) return {};
    const auto count = std::min<std::uint64_t>(size.QuadPart, limit);
    std::string text(static_cast<std::size_t>(count), '\0');
    DWORD read{};
    if (!SetFilePointerEx(handle.value, {.QuadPart = size.QuadPart - static_cast<LONGLONG>(count)}, nullptr, FILE_BEGIN) ||
        !ReadFile(handle.value, text.data(), static_cast<DWORD>(count), &read, nullptr)) return {};
    text.resize(read);
    return text;
}
inline std::string stamp(const char* pattern, std::time_t time) {
    std::tm local{};
    char text[64]{};
    if (!localtime_s(&local, &time)) std::strftime(text, sizeof(text), pattern, &local);
    return text;
}
inline std::string file_date(const std::filesystem::path& file) {
    struct _stat64 info{};
    return _wstat64(file.c_str(), &info) ? std::string{} : stamp("%Y-%m-%d %H:%M", info.st_mtime);
}

// ---- Cheeky's older installations in a game's folder ----
inline constexpr wchar_t legacy_vulkan_layer_name[] = L"CheekyVulkanLayer.dll";

// Find standalone loaders and legacy Cheeky add-ons left in a game folder.
// Another mod's dxgi.dll does not have Cheeky's name in it.
inline std::vector<std::filesystem::path> cheeky_loaders(const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> found;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code ignored;
        const auto name = lower(entry->path().filename().wstring());
        if (!entry->is_regular_file(ignored)) continue;
        if (name == L"cheekyfoveateddlss.asi" || name == L"cheekyfoveateddlss.addon64") { found.push_back(entry->path()); continue; }
        if ((name != L"dxgi.dll" && name != L"version.dll" && !name.ends_with(L".asi")) || entry->file_size(ignored) > 8U << 20) continue;
        const std::wstring_view mark = L"CheekyFoveatedDLSS";
        if (file_tail(entry->path(), 8U << 20).find(std::string_view(reinterpret_cast<const char*>(mark.data()), mark.size() * sizeof(wchar_t))) != std::string::npos)
            found.push_back(entry->path());
    }
    std::sort(found.begin(), found.end());
    return found;
}
// Another way of loading Cheeky beside the game. The layer then stays off, so
// the app could not control it. Empty when there is none.
inline std::filesystem::path other_cheeky(const std::filesystem::path& executable) {
    const auto found = cheeky_loaders(executable.parent_path());
    return found.empty() ? std::filesystem::path{} : found.front();
}
// What those loaders load. Does nothing without one.
inline std::filesystem::path cheeky_folder(const std::filesystem::path& folder) {
    std::error_code error;
    const auto files = folder / L"CheekyFoveatedDLSS";
    for (const auto* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll"})
        if (std::filesystem::is_regular_file(files / name, error)) return files;
    return {};
}
// Everything of such an installation, the loaders first: without them the rest does nothing.
inline std::vector<std::filesystem::path> old_cheeky(const std::filesystem::path& folder) {
    std::error_code error;
    if (std::filesystem::is_regular_file(native_vr::marker(folder), error)) return {}; // Managed through Native VR in Companion.
    auto files = cheeky_loaders(folder);
    if (const auto extra = cheeky_folder(folder); !extra.empty()) files.push_back(extra);
    if (const auto vulkan_layer = folder / legacy_vulkan_layer_name; std::filesystem::is_regular_file(vulkan_layer, error))
        files.push_back(vulkan_layer);
    if (const auto log = folder / L"CheekyFoveatedDLSS-Loader.log"; !files.empty() && std::filesystem::is_regular_file(log, error)) files.push_back(log);
    return files;
}
// To the Recycle Bin. Windows itself asks for permission, or says what is in use.
inline bool clean_up(const std::vector<std::filesystem::path>& files, HWND owner, FILEOP_FLAGS flags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING) {
    std::wstring list;
    for (const auto& file : files) (list += file.wstring()) += L'\0';
    if (list.empty()) return false;
    SHFILEOPSTRUCTW operation{owner, FO_DELETE, list.c_str(), nullptr, flags}; // The list ends with a second null.
    return !SHFileOperationW(&operation) && !operation.fAnyOperationsAborted;
}

// ---- OpenXR layers ----
struct Layer {
    std::filesystem::path manifest;
    std::wstring name;
    bool enabled{}, cheeky{};
};
// In the order the OpenXR loader starts them: the first is closest to the game.
inline std::vector<Layer> openxr_layers() {
    std::vector<Layer> layers;
    for (const auto root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        for (const auto& entry : listed_layers(root)) {
            Layer layer{entry.manifest, {}, entry.enabled, is_cheeky_layer(entry.manifest)};
            // The first "name" in the file is the layer's own.
            const auto text = file_tail(layer.manifest, 1U << 20);
            auto at = text.find("\"name\"");
            at = at == text.npos ? at : text.find('"', text.find(':', at));
            const auto end = at == text.npos ? at : text.find('"', at + 1);
            layer.name = end == text.npos ? layer.manifest.stem().wstring() : std::filesystem::path(reinterpret_cast<const char8_t*>(text.substr(at + 1, end - at - 1).c_str())).wstring();
            for (const auto* start : {L"XR_APILAYER_", L"XR_LAYER_"}) if (layer.name.starts_with(start)) { layer.name.erase(0, wcslen(start)); break; }
            layers.push_back(std::move(layer));
        }
    }
    return layers;
}


// ---- Problems ----
enum class Fix { none, turn_on, layer_on, layer_off, clean_up, download_nr, set_up_uevr, opencomposite, update_opencomposite, switch_opencomposite, roll_back, install_native_vr, refresh_native_vr, remove_native_vr };
struct Problem {
    std::wstring title, text;
    Fix fix{};
    std::vector<std::filesystem::path> files; // For clean_up.
    bool harmless{};                          // Good to know, nothing to repair.
    Fix also{};                               // A second choice.
    bool legacy_dxgi{};                       // Warn on Overview before the game is launched.
};
struct SetupCheck {
    std::wstring executable;
    std::filesystem::path path, nr_path;
    bool enabled{}, running{}, nr_on{};
    std::filesystem::path uevr; // As in Game.
    bool layer_off{};           // By the app's own switch.
    OpenVr vr;
    FileVersion opencomposite{}; // The newest there is, if it was looked up.
    UevrState in_uevr{UevrState::current}; // Cheeky's part in UEVR.
    bool native_vr{};
    bool prefer_openxr{};
    std::filesystem::path install_folder; // Store install folder, even before the executable is known.
    bool operator==(const SetupCheck&) const = default;
};
inline std::wstring openvr_setup_text(bool offer_proxy) {
    std::wstring text = L"OpenComposite switches compatible games to OpenXR for Cheeky Frame Gen and Universal DLSS 5. Some games or SteamVR-specific features may be incompatible.";
    if (offer_proxy)
        text += L"\n\nCheeky Hook keeps SteamVR, with live settings, eye calibration and game DLSS 5 where supported. Cheeky Frame Gen and Universal DLSS 5 are unavailable on this route.";
    return text;
}
inline bool legacy_dxgi_version(FileVersion version) {
    version[3] = 0;
    return version <= FileVersion{0, 7, 0};
}
inline std::vector<Problem> find_problems(const SetupCheck& game, const std::vector<Layer>& layers) {
    std::vector<Problem> problems;
    std::error_code error;
    const bool uevr = !game.uevr.empty();
    if (uevr && game.in_uevr == UevrState::missing)
        problems.push_back({L"Cheeky is not in UEVR yet", L"UEVR cannot start Cheeky in this game without it. Set it up once, for all your UEVR games.", Fix::set_up_uevr});
    else if (uevr && game.in_uevr == UevrState::outdated)
        problems.push_back({L"Cheeky in UEVR is another version", L"It should be the one that came with this app. Update it, for all your UEVR games.", Fix::set_up_uevr});
    else if (uevr && game.in_uevr == UevrState::none)
        problems.push_back({L"Cheeky's files for UEVR are missing", L"They belong beside this app. Run CheekyCompanionSetup.exe again."});
    const auto cheeky = std::find_if(layers.begin(), layers.end(), [](const Layer& layer) { return layer.cheeky; });
    const auto layer_problems = problems.size();
    if (!game.native_vr) {
        if (cheeky == layers.end()) problems.push_back({L"Cheeky's OpenXR layer is not installed", L"Run CheekyCompanionSetup.exe again to load Cheeky through OpenXR."});
        else if (std::none_of(layers.begin(), layers.end(), [](const Layer& layer) { return layer.cheeky && layer.enabled; }))
            problems.push_back({L"Cheeky's OpenXR layer is turned off", (game.layer_off ? std::wstring(L"The switch at the bottom left is off") : std::wstring(L"Another program or an OpenXR layer tool turned it off")) + L", so Cheeky does not start in any OpenXR game. Turn it on, then start the game again.", Fix::layer_on});
        else if (!std::filesystem::is_regular_file(cheeky->manifest.parent_path() / L"CheekyOpenXRLayer.dll", error))
            problems.push_back({L"Cheeky's OpenXR layer is incomplete", L"Its file is missing. Run CheekyCompanionSetup.exe again."});
        else if (GetEnvironmentVariableW(L"CHEEKY_OPENXR_LAYER_DISABLE", nullptr, 0))
            problems.push_back({L"Cheeky is turned off in Windows", L"The environment variable CHEEKY_OPENXR_LAYER_DISABLE is set. Remove it and sign in to Windows again."});
        else if (game.layer_off)
            problems.push_back({L"Cheeky's OpenXR layer is turned off", L"The switch at the bottom left is off, so Cheeky does not start in any OpenXR game. Turn it on, then start the game again.", Fix::layer_on});
    }
    const bool only_here = game.layer_off && problems.size() > layer_problems && problems.back().fix == Fix::layer_on &&
        std::any_of(layers.begin(), layers.end(), [](const Layer& layer) { return layer.cheeky && layer.enabled; });
    // UEVR starts Cheeky itself. The layer only adds to it, in OpenXR.
    if (uevr && problems.size() > layer_problems) {
        auto& problem = problems.back();
        problem.harmless = true;
        problem.text = L"Cheeky works without it in UEVR. Eye tracking, eye alignment and the performance overlay in OpenXR need it." + std::wstring(problem.fix == Fix::layer_on ? L"" : L" To add it, run CheekyCompanionSetup.exe.");
    }
    if (only_here) problems.push_back({L"Windows still lists the layer as on", L"It does nothing in games, but Pimax Play and OpenXR layer tools show it as on. Windows asks for permission to change that.", Fix::layer_off, {}, true});
    const bool missing = !game.path.empty() && !std::filesystem::is_regular_file(game.path, error);
    if (missing) problems.push_back({L"The game's program is gone", L"It was moved or uninstalled: " + game.path.wstring()});
    if (!game.enabled) problems.push_back({L"Cheeky is off for this game", L"Turn it on, then start the game again.", Fix::turn_on});
    if (game.native_vr) {
        const auto install = native_vr::installation_for(game.path);
        const bool legacy = install && !install->shared_runtime;
        const bool complete = install && std::filesystem::is_regular_file(game.path.parent_path() / install->loader(), error);
        if (legacy) problems.push_back({L"Older Native VR Proxy installed", L"Close the game and remove its older proxy here. Diagnostics will then show the setup options for this game. Your game settings will be kept.",
            Fix::remove_native_vr});
        else if (complete) problems.push_back({L"Native VR Proxy installed", L"The game's loader starts Cheeky from the shared installation. Remove the proxy here before switching to OpenComposite.",
            Fix::refresh_native_vr, {}, true, Fix::remove_native_vr});
        else problems.push_back({L"Native VR Proxy loader is missing", L"A game update or file check may have removed it. Refresh the proxy to restore the loader.",
            Fix::refresh_native_vr, {}, false, Fix::remove_native_vr});
        if (install && install->shared_runtime && (cheeky == layers.end() ||
                !std::filesystem::is_regular_file(cheeky->manifest.parent_path() / L"Host" / native_vr::host_name, error) ||
                !std::filesystem::is_regular_file(cheeky->manifest.parent_path() / L"Host" / native_vr::runtime_name, error)))
            problems.push_back({L"The shared Cheeky runtime is missing", L"Run CheekyCompanionSetup.exe to restore the files the Native VR Proxy loads."});
    } else if (const bool pending = pending_selection(game.executable); !uevr &&
        (game.vr.offers_opencomposite(pending) || (game.prefer_openxr && game.vr.has_opencomposite_target()))) {
        if (game.prefer_openxr)
            problems.push_back({L"OpenComposite is available", L"You launch this game with OpenXR. OpenComposite is available for SteamVR launches.",
                Fix::opencomposite, {}, true});
        else if (pending)
            problems.push_back({L"OpenComposite is available", L"OpenVR files were found in the game's install folder. " + openvr_setup_text(false) +
                L" The Cheeky Hook needs the executable location.", Fix::opencomposite, {}, true, Fix::install_native_vr});
        else
            problems.push_back({game.vr.only_steamvr() ? L"This game uses SteamVR, not OpenXR" : L"This game starts in SteamVR",
                openvr_setup_text(game.vr.can_install_native_vr()), Fix::opencomposite, {}, false,
                game.vr.can_install_native_vr() ? Fix::install_native_vr : Fix::none});
    } else if (game.vr.installed && game.vr.other && !game.vr.managed && !uevr)
        problems.push_back({L"Another OpenComposite is installed", L"Cheeky can load with it, but it is not the build made to work with Cheeky. Switching keeps the other one as openvr_api.dll_opencomposite, so you can roll back.",
            Fix::switch_opencomposite, {}, true, game.vr.can_roll_back ? Fix::roll_back : Fix::none});
    else if (game.vr.installed && !game.vr.managed && !uevr) {
        const auto back = game.vr.can_roll_back ? Fix::roll_back : Fix::none;
        const bool known = game.vr.version != FileVersion{}, newer = known && game.vr.version < game.opencomposite;
        problems.push_back({L"Cheeky's OpenComposite " + (known ? version_name(game.vr.version) + L" " : std::wstring{}) + L"is installed",
            (newer ? L"Version " + version_name(game.opencomposite) + L" is available. " : std::wstring{}) + L"It makes this game run on OpenXR. A game update or Steam's file check can undo that. Then install it again here.",
            newer ? Fix::update_opencomposite : back, {}, true, newer ? back : Fix::none});
    }
    else if (!missing && !game.path.empty() && !uevr && game.vr.can_install_native_vr())
        problems.push_back({L"Native VR is available", L"The local proxy keeps the game's native VR runtime. Cheeky Frame Gen and Universal DLSS 5 require OpenXR.", Fix::install_native_vr, {}, true});
    const auto folder = game.path.empty() ? game.install_folder : game.path.parent_path();
    if (!game.native_vr && folder.is_absolute() && folder.has_relative_path()) {
        auto files = old_cheeky(folder);
        std::wstring names;
        bool has_dxgi{}, legacy_dxgi{};
        // Only the loaders can start Cheeky on their own.
        for (const auto& file : files) {
            const auto name = file.filename().wstring();
            if (name == native_vr::folder_name || name == legacy_vulkan_layer_name || name == L"CheekyFoveatedDLSS-Loader.log") break;
            names += (names.empty() ? L"" : L", ") + name;
            if (lower(name) == L"dxgi.dll") {
                has_dxgi = true;
                auto version = file_version(file);
                if (version == FileVersion{}) version = parse_version(narrow(version_text(file, L"FileVersion")));
                legacy_dxgi = legacy_dxgi_version(version);
            }
        }
        if (!names.empty()) {
            std::wstring text = L"It loads Cheeky a second way, which can crash the game: " + names + L". Clean up removes only Cheeky's own files.";
            if (has_dxgi && std::filesystem::exists(folder / L"dxgi2.dll", error)) text += L" The game also has a dxgi2.dll. If that is another mod, rename it to dxgi.dll afterwards.";
            problems.push_back({.title = L"An older Cheeky is in the game's folder", .text = std::move(text),
                .fix = Fix::clean_up, .files = std::move(files), .legacy_dxgi = legacy_dxgi});
        } else if (!files.empty())
            problems.push_back({L"Files left from an older Cheeky", L"Clean up lists the leftover standalone files and moves them to the Recycle Bin.", Fix::clean_up, std::move(files), true});
    }
    if (game.nr_on && game.nr_path.empty()) problems.push_back({L"The DLSS 5 file is missing", L"DLSS 5 is on, but it needs a file from NVIDIA. Download it once for all games.", Fix::download_nr});
    std::wstring others;
    int number{};
    bool any{};
    for (const auto& layer : layers) {
        if (!layer.enabled || (layer.cheeky && game.layer_off)) continue;
        any |= !layer.cheeky;
        others += (others.empty() ? L"" : L", ") + std::to_wstring(++number) + L". " + (layer.cheeky ? std::wstring(L"Cheeky") : layer.name);
    }
    if (any) problems.push_back({L"Other OpenXR layers are on", L"They run in every OpenXR game. If a game crashes, try it with them off. In loading order: " + others + L".", Fix::none, {}, true});
    std::stable_sort(problems.begin(), problems.end(), [](const Problem& a, const Problem& b) { return a.harmless < b.harmless; });
    return problems;
}

// ---- Support ZIP ----
// The files of an archive made by write_support_zip, which stores them as they are.
inline std::vector<SupportFile> read_support_zip(const std::filesystem::path& file) {
    const auto data = file_tail(file, 32U << 20);
    const auto number = [&](std::size_t at, int bytes) { std::uint32_t n{}; while (bytes--) n = n << 8 | static_cast<unsigned char>(data[at + bytes]); return n; };
    std::vector<SupportFile> files;
    for (std::size_t at = 0; at + 30 <= data.size() && number(at, 4) == 0x04034b50;) {
        const std::size_t size = number(at + 18, 4), name = number(at + 26, 2), begin = at + 30 + name + number(at + 28, 2);
        if (number(at + 8, 2) != 0 || number(at + 6, 2) & 8 || begin > data.size() || size > data.size() - begin) break;
        files.push_back({data.substr(at + 30, name), data.substr(begin, size)});
        at = begin + size;
    }
    return files;
}
// The user's folder has their name in it. Also as written in JSON and in URLs.
inline void hide_profile(std::string& text, const std::string& profile) {
    if (profile.size() < 4) return;
    std::string escaped, slashes = profile;
    for (const char c : profile) { escaped += c; if (c == '\\') escaped += c; }
    std::replace(slashes.begin(), slashes.end(), '\\', '/');
    const auto same = [](char a, char b) { return tolower(static_cast<unsigned char>(a)) == tolower(static_cast<unsigned char>(b)); };
    for (const auto& form : {escaped, profile, slashes}) {
        std::string out;
        auto from = text.begin();
        for (auto found = text.begin(); (found = std::search(from, text.end(), form.begin(), form.end(), same)) != text.end(); from = found + form.size())
            out.append(from, found).append("%USERPROFILE%");
        if (from != text.begin()) text = out.append(from, text.end());
    }
}
inline std::wstring environment(const wchar_t* name) {
    std::wstring text(32768, L'\0');
    text.resize(std::min<std::size_t>(GetEnvironmentVariableW(name, text.data(), static_cast<DWORD>(text.size())), text.size() - 1));
    return text;
}
// Crashes of the game, and resets of the graphics driver, from the last two weeks.
inline std::string windows_events(const std::wstring& executable) {
    struct Event { EVT_HANDLE value{}; ~Event() { if (value) EvtClose(value); } };
    const auto field = [](const std::wstring& xml, const wchar_t* after, wchar_t end) {
        const auto at = xml.find(after);
        const auto from = at + wcslen(after), to = at == xml.npos ? at : xml.find(end, from);
        return to == xml.npos ? std::wstring{} : xml.substr(from, to - from);
    };
    std::string out;
    const auto read = [&](const wchar_t* log, const wchar_t* query, int most, const auto& wanted) {
        Event result{EvtQuery(nullptr, log, query, EvtQueryChannelPath | EvtQueryReverseDirection)};
        if (!result.value) { out += narrow(log) + ": unavailable (Windows error " + std::to_string(GetLastError()) + ")\r\n"; return; }
        for (int seen = 0; most && seen < 2000; ++seen) {
            Event event;
            DWORD count{}, bytes{}, values{};
            if (!EvtNext(result.value, 1, &event.value, 1000, 0, &count) || !count) break;
            EvtRender(nullptr, event.value, EvtRenderEventXml, 0, nullptr, &bytes, &values);
            std::wstring xml(bytes / sizeof(wchar_t) + 1, L'\0');
            if (!EvtRender(nullptr, event.value, EvtRenderEventXml, static_cast<DWORD>(xml.size() * sizeof(wchar_t)), xml.data(), &bytes, &values)) continue;
            xml.resize(wcsnlen(xml.data(), xml.size()));
            if (!wanted(lower(xml))) continue;
            --most;
            const auto quote = xml.find(L"Provider Name='") != xml.npos ? L'\'' : L'"';
            const auto q = std::wstring(1, quote);
            std::wstring line = field(xml, (L"SystemTime=" + q).c_str(), quote) + L"  " + field(xml, (L"Provider Name=" + q).c_str(), quote) + L"  ";
            if (const auto id = xml.find(L"<EventID"); id != xml.npos) line += field(xml.substr(id), L">", L'<');
            for (auto at = xml.find(L"<Data"); at != xml.npos; at = xml.find(L"<Data", at + 5)) { // The rest names the computer and the user.
                const auto from = xml.find(L'>', at), to = xml.find(L"</Data>", at);
                if (from != xml.npos && to != xml.npos && to > from + 1 && xml[from - 1] != L'/') line += L" | " + xml.substr(from + 1, std::min<std::size_t>(to - from - 1, 400));
            }
            out += narrow(line) + "\r\n";
        }
    };
    out += "Times are UTC.\r\n\r\nCrashes of " + narrow(executable) + " and of the graphics driver:\r\n";
    read(L"Application", L"*[System[Provider[@Name='Application Error' or @Name='Application Hang' or @Name='Windows Error Reporting'] and TimeCreated[timediff(@SystemTime) <= 1209600000]]]",
        40, [name = lower(executable)](const std::wstring& xml) { return xml.find(name) != xml.npos || xml.find(L"livekernelevent") != xml.npos; });
    out += "\r\nGraphics driver messages:\r\n";
    read(L"System", L"*[System[Provider[@Name='nvlddmkm' or @Name='Display' or @Name='amdkmdag' or @Name='amdwddmg'] and TimeCreated[timediff(@SystemTime) <= 1209600000]]]",
        40, [](const std::wstring&) { return true; });
    return out;
}
inline std::string dlss_versions(const std::filesystem::path& folder, std::chrono::milliseconds limit = std::chrono::seconds(8)) {
    std::string out;
    std::error_code error;
    const auto end_time = std::chrono::steady_clock::now() + limit;
    namespace fs = std::filesystem;
    for (fs::recursive_directory_iterator entry(folder, fs::directory_options::skip_permission_denied, error), end; !error && entry != end; entry.increment(error)) {
        if (std::chrono::steady_clock::now() > end_time) { out += "  (the search took too long and stopped here)\r\n"; break; }
        const auto name = lower(entry->path().filename().wstring());
        if (!name.ends_with(L".dll") || (!name.starts_with(L"nvngx_") && !name.starts_with(L"sl."))) continue;
        out += "  " + narrow(entry->path().lexically_relative(folder).wstring()) + "  " + narrow(version_text(entry->path(), L"FileVersion")) + "\r\n";
    }
    return out.empty() ? "  none found\r\n" : out;
}
inline std::string system_summary() {
    const auto text = [](const wchar_t* key, const wchar_t* name) { return narrow(registry_text(HKEY_LOCAL_MACHINE, key, name)); };
    constexpr wchar_t windows[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD revision{}, bytes = sizeof(revision);
    RegGetValueW(HKEY_LOCAL_MACHINE, windows, L"UBR", RRF_RT_REG_DWORD, nullptr, &revision, &bytes);
    std::string out = "Windows: " + text(windows, L"DisplayVersion") + " build " + text(windows, L"CurrentBuild") + "." + std::to_string(revision) + "\r\n";
    for (int i = 0; i < 10; ++i) {
        const auto key = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\000" + std::to_wstring(i);
        if (const auto name = text(key.c_str(), L"DriverDesc"); !name.empty()) out += "Graphics: " + name + ", driver " + text(key.c_str(), L"DriverVersion") + "\r\n";
    }
    return out;
}
inline std::string cheeky_version() { return std::string("Cheeky " CHEEKY_VERSION) + (foveated_dlss::debug_controls ? ", debug build" : ""); }

struct SupportZip {
    std::filesystem::path file;
    std::string summary; // For the issue's text.
};
// Throws when it cannot be written. live: the files of the running game's own
// archive, which has its state, logs and pictures of both eyes.
inline SupportZip create_support_zip(const SetupCheck& game, std::vector<SupportFile> files, const std::filesystem::path& temporary = std::filesystem::temp_directory_path()) {
    constexpr std::size_t most = 19U << 20, log_limit = 2U << 20;
    const auto settings = config_directory(game.executable);
    const bool uevr = !game.uevr.empty();
    if (settings.empty()) throw std::runtime_error("No settings folder");
    const auto has = [&](const std::string& name) { return std::any_of(files.begin(), files.end(), [&](const SupportFile& file) { return file.name == name; }); };
    std::size_t total{};
    for (const auto& file : files) total += file.contents.size();
    std::string skipped;
    const auto add = [&](const std::string& name, std::string contents) {
        if (contents.empty() || has(name)) return;
        if (total + contents.size() > most || files.size() > 200) { skipped += "Left out, too large: " + name + "\r\n"; return; }
        total += contents.size();
        files.push_back({name, std::move(contents)});
    };
    const bool live = !files.empty();
    const auto layers = openxr_layers();
    const auto problems = find_problems(game, layers);

    std::string summary = cheeky_version() + (game.native_vr ? " (Native VR)" : uevr ? " (UEVR)" : " (OpenXR)") + "\r\nGame: " + narrow(game.executable) + (live ? ", running" : game.running ? ", running, not answering" : ", closed") + "\r\n" + system_summary();
    std::string about = summary + "Created: " + stamp("%Y-%m-%d %H:%M", std::time(nullptr)) + "\r\nProgram: " + (game.path.empty() ? std::string("unknown") : narrow(game.path.wstring()) + "  " + file_date(game.path)) +
        "\r\nCheeky on for this game: " + (game.enabled ? "yes" : "no") + "\r\nDLSS 5 file: " + (game.nr_path.empty() ? std::string("not found") : narrow(game.nr_path.wstring()) + "  " + narrow(version_text(game.nr_path, L"FileVersion"))) + "\r\n";
    about += "\r\nProblems found:\r\n";
    if (std::none_of(problems.begin(), problems.end(), [](const Problem& problem) { return !problem.harmless; })) about += "  none\r\n";
    for (const auto& problem : problems) {
        about += std::string(problem.harmless ? "  (note) " : "  ") + narrow(problem.title) + ": " + narrow(problem.text) + "\r\n";
        if (!problem.harmless) summary += "Found: " + narrow(problem.title) + "\r\n";
    }
    about += "\r\nOpenXR layers, in loading order:\r\n";
    for (const auto& layer : layers) about += std::string(layer.enabled ? "  on   " : "  off  ") + narrow(layer.name) + "  " + narrow(layer.manifest.wstring()) + "\r\n";
    about += "OpenXR runtime: " + narrow(registry_text(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime")) + "\r\n";
    if (const auto directory = layer_directory(); !directory.empty()) {
        about += "\r\nCheeky's files in " + narrow(directory.wstring()) + ":\r\n";
        for (const auto* name : {L"CheekyOpenXRLayer.dll", L"Host\\CheekyFoveatedDLSSHost.dll", L"Host\\CheekyFoveatedDLSSRuntime.dll", L"CheekyCompanion.exe"})
            about += "  " + narrow(name) + "  " + file_date(directory / name) + "\r\n";
    }
    about += "\r\nNVIDIA files in the game's folder:\r\n" + (game.path.empty() ? std::string("  the game's folder is unknown\r\n") : dlss_versions(game_folder(game.path)));

    if (uevr) {
        about += "\r\nCheeky's files in UEVR:\r\n";
        for (const auto& file : uevr_files({}, game.uevr.parent_path())) about += "  " + narrow(file.target.wstring()) + "  " + file_date(file.target) + "\r\n";
        for (const auto& file : old_uevr_plugins(game.uevr.parent_path())) about += "  older: " + narrow(file.wstring()) + "  " + file_date(file) + "\r\n";
    }

    add("windows-events.txt", windows_events(game.executable));
    if (!has("settings.ini")) add("settings.ini", file_tail(settings / L"CheekyFoveatedDLSS.ini", log_limit));
    if (uevr) for (const auto* name : {"log.txt", "config.txt"}) add(name, file_tail(game.uevr / name, log_limit)); // UEVR's own.
    std::error_code error;
    for (std::filesystem::directory_iterator entry(settings, error), end; !error && entry != end; entry.increment(error))
        if (const auto name = entry->path().filename(); lower(name.extension().wstring()) == L".log" && name.wstring().find_first_of(L"/\\:") == std::wstring::npos)
            add(narrow(name.wstring()), file_tail(entry->path(), log_limit));
    // The layer's own logs, one per start of any OpenXR program. They name the settings folder, so the game.
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> logs;
    for (std::filesystem::directory_iterator entry(temporary, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().filename().wstring();
        std::error_code ignored;
        if (name.starts_with(L"CheekyOpenXR-") && name.ends_with(L".log")) logs.emplace_back(entry->last_write_time(ignored), entry->path());
    }
    std::sort(logs.begin(), logs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    const auto stem = std::filesystem::path(game.executable).stem().wstring();
    int taken{};
    for (std::size_t i = 0; i < logs.size() && i < 60 && taken < 3; ++i) {
        std::ifstream log(logs[i].second, std::ios::binary);
        std::string start(64U << 10, '\0');
        log.read(start.data(), static_cast<std::streamsize>(start.size()));
        start.resize(static_cast<std::size_t>(log.gcount()));
        const auto size = MultiByteToWideChar(CP_UTF8, 0, start.data(), static_cast<int>(start.size()), nullptr, 0);
        std::wstring text(static_cast<std::size_t>(size), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, start.data(), static_cast<int>(start.size()), text.data(), size);
        if (lower(text).find(L"\\" + lower(stem)) == text.npos) continue;
        ++taken;
        add(narrow(logs[i].second.filename().wstring()), file_tail(logs[i].second, log_limit));
    }
    if (!skipped.empty()) about += "\r\n" + skipped;
    files.insert(files.begin(), {"companion.txt", std::move(about)});

    const auto profile = narrow(environment(L"USERPROFILE"));
    for (auto& file : files)
        if (const auto type = std::filesystem::path(lower(std::filesystem::path(file.name).wstring())).extension(); type == L".txt" || type == L".log" || type == L".ini" || type == L".json" || type == L".md")
            hide_profile(file.contents, profile);
    const auto folder = settings / L"support";
    std::filesystem::create_directories(folder);
    const auto name = std::filesystem::path((game.native_vr ? "Cheeky-NativeVR-" : uevr ? "Cheeky-UEVR-" : "Cheeky-OpenXR-") + stamp("%Y%m%d-%H%M%S", std::time(nullptr)));
    auto partial = folder / name, zip = folder / name;
    partial += L".partial"; zip += L".zip";
    foveated_dlss::write_support_zip(partial, files);
    std::filesystem::rename(partial, zip);
    return {zip, summary};
}
// Asks the running game for its own archive first. Takes a few seconds, so not for the window's thread.
inline SupportZip support_zip(const SetupCheck& game) {
    std::vector<SupportFile> files;
    for (const auto& running : running_games()) {
        if (lower(running.executable.filename().wstring()) != lower(game.executable)) continue;
        std::string text;
        if (!send_request(running.pid, "snapshot", text)) break;
        const auto before = read_status(text).report_zip;
        std::string answer;
        if (!send_request(running.pid, "1\n1\nreport\n", answer)) break;
        for (const auto end = GetTickCount64() + 20000; GetTickCount64() < end;) {
            Sleep(250);
            if (!send_request(running.pid, "snapshot", text)) break;
            const auto now = read_status(text);
            if (now.report_busy || now.report_zip.empty() || now.report_zip == before) continue;
            const std::filesystem::path made(reinterpret_cast<const char8_t*>(now.report_zip.c_str()));
            files = read_support_zip(made);
            std::error_code ignored;
            // Everything in it goes into the new one.
            if (!files.empty() && made.parent_path() == config_directory(running.executable) / L"support") std::filesystem::remove(made, ignored);
            break;
        }
        break;
    }
    return create_support_zip(game, std::move(files));
}
}
