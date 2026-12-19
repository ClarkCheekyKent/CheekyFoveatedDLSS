#pragma once
// What external tools and Cheeky share about games started by the OpenXR
// layer or by the UEVR bridge: the per-game switch, the settings folder, the
// list of running games and the local command pipe. Windows and the standard
// library only.
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>
#pragma comment(lib, "advapi32.lib")

namespace cheeky::companion {
inline constexpr wchar_t openxr_key[] = L"Software\\CheekyFoveatedDLSS\\OpenXR";
inline constexpr wchar_t games_key[] = L"Software\\CheekyFoveatedDLSS\\OpenXR\\Games";
// UEVR's folder for each game that last started Cheeky through UEVR.
inline constexpr wchar_t uevr_key[] = L"Software\\CheekyFoveatedDLSS\\UEVR\\Games";
// Where each game was last seen, to show its proper name and to start it.
inline constexpr wchar_t paths_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Games";
inline constexpr wchar_t running_key[] = L"Software\\CheekyFoveatedDLSS\\OpenXR\\Running";

struct Handle {
    HANDLE value{};
    Handle(HANDLE h = nullptr) noexcept : value(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value) CloseHandle(value); }
    void reset(HANDLE h = nullptr) noexcept { if (value) CloseHandle(value); value = h == INVALID_HANDLE_VALUE ? nullptr : h; }
    explicit operator bool() const noexcept { return value != nullptr; }
};
struct Key {
    HKEY value{};
    Key() = default;
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    ~Key() { if (value) RegCloseKey(value); }
};

inline std::filesystem::path module_file(HMODULE module = nullptr) {
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    return path;
}
inline std::wstring lower(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(std::towlower(c));
    return text;
}

// ---- Switch for the whole OpenXR layer ----
// Windows lists the layers of every OpenXR game here: 0 is on, anything else is
// off. Pimax Play and layer tools show the same list. Changing it needs an administrator.
inline const HKEY layers_root = HKEY_LOCAL_MACHINE;
inline constexpr wchar_t layers_key[] = L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit";
struct LayerEntry { std::filesystem::path manifest; bool enabled{}; };
inline bool is_cheeky_layer(const std::filesystem::path& manifest) { return lower(manifest.filename().wstring()) == L"xr_apilayer_cheeky_foveated_dlss.json"; }
// In the order the OpenXR loader starts them.
inline std::vector<LayerEntry> listed_layers(HKEY root = layers_root) {
    std::vector<LayerEntry> layers;
    Key key;
    if (RegOpenKeyExW(root, layers_key, 0, KEY_READ | KEY_WOW64_64KEY, &key.value) != ERROR_SUCCESS) return layers;
    std::vector<wchar_t> name(16384);
    for (DWORD i = 0;; ++i) {
        DWORD length = static_cast<DWORD>(name.size()), value{}, bytes = sizeof(value), type{};
        const auto result = RegEnumValueW(key.value, i, name.data(), &length, nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes);
        if (result != ERROR_SUCCESS && result != ERROR_MORE_DATA) return layers;
        layers.push_back({name.data(), result == ERROR_SUCCESS && type == REG_DWORD && value == 0});
    }
}
enum class LayerState { missing, off, on };
inline LayerState windows_layer() {
    auto state = LayerState::missing;
    for (const auto& layer : listed_layers()) if (is_cheeky_layer(layer.manifest)) state = std::max(state, layer.enabled ? LayerState::on : LayerState::off);
    return state;
}
// Only ever changes entries that setup made.
inline DWORD set_windows_layer(bool on) {
    const auto wanted = on ? LayerState::on : LayerState::off, state = windows_layer();
    if (state == LayerState::missing) return ERROR_FILE_NOT_FOUND;
    if (state == wanted) return ERROR_SUCCESS;
    Key key;
    if (const auto result = RegOpenKeyExW(layers_root, layers_key, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.value)) return static_cast<DWORD>(result);
    const DWORD value = on ? 0 : 1;
    for (const auto& layer : listed_layers())
        if (is_cheeky_layer(layer.manifest))
            if (const auto result = RegSetValueExW(key.value, layer.manifest.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value))) return static_cast<DWORD>(result);
    return ERROR_SUCCESS;
}
// The folder of the layer that games load, whose Host subfolder has the files
// that run in them. Also while it is turned off, unless another copy is on.
inline std::filesystem::path layer_directory() {
    std::filesystem::path found;
    for (const auto& layer : listed_layers()) {
        if (!is_cheeky_layer(layer.manifest)) continue;
        if (layer.enabled) return layer.manifest.parent_path();
        if (found.empty()) found = layer.manifest.parent_path();
    }
    return found;
}
// The same for this user alone, which needs no administrator: the layer then
// loads but only passes calls on. Read when a game starts OpenXR, so a running
// game keeps what it started with.
inline constexpr wchar_t layer_off_value[] = L"LayerOff";
inline bool layer_off() {
    DWORD value{}, bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, openxr_key, layer_off_value, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS && value == 1;
}
inline bool set_layer_off(bool off) {
    if (!off) {
        const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, openxr_key, layer_off_value);
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    const DWORD value = 1;
    return RegSetKeyValueW(HKEY_CURRENT_USER, openxr_key, layer_off_value, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

// ---- Per-game switch, by executable file name ----
// HKCU decides when it has a value, so a user can turn off a machine-wide one.
inline bool machine_opt_in(const std::wstring& executable) {
    DWORD value{}, bytes = sizeof(value);
    return RegGetValueW(HKEY_LOCAL_MACHINE, games_key, lower(executable).c_str(), RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS
        && value == 1;
}
inline bool opted_in(const std::wstring& executable) {
    if (executable.empty()) return false;
    DWORD value{}, bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, games_key, lower(executable).c_str(), RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS)
        return value == 1;
    return machine_opt_in(executable);
}
inline bool valid_executable_name(const std::wstring& name) {
    return name.size() > 4 && lower(name).ends_with(L".exe") && name.find_first_of(L"\\/:*?\"<>|") == name.npos;
}
// The layer reads it when the game starts, the UEVR bridge also while it runs.
inline bool set_opted_in(const std::wstring& executable, bool enabled) {
    if (!valid_executable_name(executable)) return false;
    const auto name = lower(executable);
    if (!enabled && !machine_opt_in(name)) {
        const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, games_key, name.c_str());
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    const DWORD value = enabled;
    return RegSetKeyValueW(HKEY_CURRENT_USER, games_key, name.c_str(), REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}
inline std::vector<std::wstring> enabled_games() {
    std::vector<std::wstring> games;
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        Key key;
        if (RegOpenKeyExW(root, games_key, 0, KEY_READ, &key.value) != ERROR_SUCCESS) continue;
        std::vector<wchar_t> name(16384);
        for (DWORD i = 0;; ++i) {
            auto length = static_cast<DWORD>(name.size());
            const auto result = RegEnumValueW(key.value, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
            if (result == ERROR_NO_MORE_ITEMS) break;
            if (result != ERROR_SUCCESS) continue;
            auto game = lower({name.data(), length});
            if (valid_executable_name(game) && opted_in(game) && std::find(games.begin(), games.end(), game) == games.end())
                games.push_back(std::move(game));
        }
    }
    std::sort(games.begin(), games.end());
    return games;
}

// ---- Settings folder ----
// One per game: the layer's own folder is shared and not user-writable.
inline std::filesystem::path config_directory(const std::filesystem::path& executable) {
    std::wstring local(32768, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), static_cast<DWORD>(local.size()));
    const auto name = executable.stem();
    if (!length || length >= local.size() || name.empty()) return {};
    local.resize(length);
    return std::filesystem::path(local) / L"CheekyFoveatedDLSS" / name;
}

inline std::wstring registry_text(HKEY key, const wchar_t* subkey, const wchar_t* name) {
    DWORD bytes{};
    if (RegGetValueW(key, subkey, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes < sizeof(wchar_t)) return {};
    std::wstring text(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(key, subkey, name, RRF_RT_REG_SZ, nullptr, text.data(), &bytes) != ERROR_SUCCESS) return {};
    text.resize(bytes / sizeof(wchar_t) - 1);
    return text;
}
inline bool remember_folder(const wchar_t* key, const std::filesystem::path& executable, const std::filesystem::path& folder) {
    const auto name = lower(executable.filename().wstring());
    const auto text = folder.wstring();
    return valid_executable_name(name) && (registry_text(HKEY_CURRENT_USER, key, name.c_str()) == text ||
        RegSetKeyValueW(HKEY_CURRENT_USER, key, name.c_str(), REG_SZ, text.c_str(), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
}
inline std::filesystem::path known_path(const std::wstring& executable) { return registry_text(HKEY_CURRENT_USER, paths_key, lower(executable).c_str()); }
inline void remember_path(const std::filesystem::path& path) { remember_folder(paths_key, path, path); }
// Taken off the companion's list by the user. Their settings stay.
inline constexpr wchar_t removed_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Removed";
inline bool is_removed(const std::wstring& executable) {
    return RegGetValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str(), RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}
inline void set_removed(const std::wstring& executable, bool removed) {
    const DWORD value = 1;
    if (removed) RegSetKeyValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str(), REG_DWORD, &value, sizeof(value));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, removed_key, lower(executable).c_str());
}

// ---- UEVR ----
// UEVR's folder for a game that UEVR was used with. Empty for a game that last
// started Cheeky another way, or whose folder is gone.
inline std::filesystem::path uevr_profile(const std::filesystem::path& executable) {
    std::error_code error;
    std::filesystem::path folder(registry_text(HKEY_CURRENT_USER, uevr_key, lower(executable.filename().wstring()).c_str()));
    return !folder.empty() && std::filesystem::is_directory(folder, error) ? folder : std::filesystem::path{};
}
inline void remember_uevr(const std::filesystem::path& executable, const std::filesystem::path& profile) {
    if (profile.empty()) RegDeleteKeyValueW(HKEY_CURRENT_USER, uevr_key, lower(executable.filename().wstring()).c_str());
    else remember_folder(uevr_key, executable, profile);
}
// Where Unreal Engine games have their program. UEVR also makes folders for
// launchers and tools it was once injected into by mistake.
inline bool is_unreal_game(const std::filesystem::path& executable) { return lower(executable.wstring()).find(L"\\binaries\\win64\\") != std::wstring::npos; }
// Cheeky once kept a UEVR game's settings in UEVR's folder. They are copied once,
// never over settings that are already there.
inline void carry_over_settings(const std::filesystem::path& executable, const std::filesystem::path& profile) {
    const auto config = config_directory(executable);
    std::error_code error;
    if (profile.empty() || config.empty() || std::filesystem::exists(config / L"CheekyFoveatedDLSS.ini", error) ||
        !std::filesystem::is_regular_file(profile / L"CheekyFoveatedDLSS.ini", error)) return;
    std::filesystem::create_directories(config, error);
    for (const auto* name : {L"CheekyOverlay.ini", L"CheekyFoveatedDLSS.ini"}) std::filesystem::copy_file(profile / name, config / name, error);
}

// ---- Running games ----
// Entries are volatile, so none survives a logoff. A game that exits or
// crashes cannot be relied on to remove its own, so readers check that the
// process is still the one that wrote the entry and drop it otherwise.
struct RunningGame {
    DWORD pid{};
    std::filesystem::path executable, config;
    std::wstring pipe;
};
inline std::wstring pipe_name(DWORD pid) { return L"\\\\.\\pipe\\CheekyFoveatedDLSS-" + std::to_wstring(pid); }
inline std::uint64_t creation_time(HANDLE process) noexcept {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return std::uint64_t{created.dwHighDateTime} << 32 | created.dwLowDateTime;
}
inline bool publish_running_game(const std::filesystem::path& executable, const std::filesystem::path& config, bool uevr = false) {
    if (!uevr) remember_uevr(executable, {}); // UEVR's own folder is noted by uevr/plugin.cpp.
    Key parent, running, entry;
    const auto create = [](HKEY root, const wchar_t* name, DWORD options, HKEY* out) {
        return RegCreateKeyExW(root, name, 0, nullptr, options, KEY_READ | KEY_WRITE, nullptr, out, nullptr) == ERROR_SUCCESS;
    };
    const auto pid = GetCurrentProcessId();
    const auto text = [&](const wchar_t* name, const std::wstring& value) {
        return RegSetValueExW(entry.value, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    const auto created = creation_time(GetCurrentProcess());
    return create(HKEY_CURRENT_USER, openxr_key, REG_OPTION_NON_VOLATILE, &parent.value) &&
        create(parent.value, L"Running", REG_OPTION_VOLATILE, &running.value) &&
        create(running.value, std::to_wstring(pid).c_str(), REG_OPTION_VOLATILE, &entry.value) &&
        text(L"Executable", executable.wstring()) && text(L"Config", config.wstring()) && text(L"Pipe", pipe_name(pid)) &&
        // Last: an entry without it is incomplete and ignored.
        RegSetValueExW(entry.value, L"Created", 0, REG_QWORD, reinterpret_cast<const BYTE*>(&created), sizeof(created)) == ERROR_SUCCESS;
}
inline std::vector<RunningGame> running_games() {
    std::vector<RunningGame> games;
    std::vector<std::wstring> stale;
    Key key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, running_key, 0, KEY_READ | KEY_WRITE, &key.value) != ERROR_SUCCESS) return games;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256]{};
        DWORD length = 256;
        const auto result = RegEnumKeyExW(key.value, i, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (result == ERROR_NO_MORE_ITEMS) break;
        if (result != ERROR_SUCCESS) continue;
        RunningGame game;
        game.pid = static_cast<DWORD>(std::wcstoul(name, nullptr, 10));
        std::uint64_t created{};
        DWORD bytes = sizeof(created), exit_code{};
        if (!game.pid || RegGetValueW(key.value, name, L"Created", RRF_RT_REG_QWORD, nullptr, &created, &bytes) != ERROR_SUCCESS) continue;
        const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game.pid));
        const bool alive = process ? creation_time(process.value) == created && GetExitCodeProcess(process.value, &exit_code) && exit_code == STILL_ACTIVE
                                   : GetLastError() == ERROR_ACCESS_DENIED;
        if (!alive) { stale.emplace_back(name); continue; }
        game.executable = registry_text(key.value, name, L"Executable");
        game.config = registry_text(key.value, name, L"Config");
        game.pipe = registry_text(key.value, name, L"Pipe");
        if (!game.executable.empty() && game.pipe == pipe_name(game.pid)) games.push_back(std::move(game));
    }
    for (const auto& name : stale) RegDeleteKeyW(key.value, name.c_str());
    return games;
}

// ---- Command pipe ----
// Message pipe for the same user on the same PC. One request, one reply:
//   "snapshot"                        -> "ok\n" + the CheekyRuntime_Snapshot JSON
//   a CheekyRuntime_Command request   -> "ok\n" or "failed\n", then the status message
// A connection may send further requests, but an idle one is dropped.
inline constexpr DWORD pipe_request_capacity = 8192;
inline constexpr DWORD pipe_idle_ms = 2000;

// Finishes one overlapped operation, cancelling it after the timeout.
inline DWORD finish_io(HANDLE file, OVERLAPPED& io, BOOL started, DWORD timeout, DWORD& bytes) noexcept {
    bytes = 0;
    const auto error = started ? ERROR_SUCCESS : GetLastError();
    if (error != ERROR_SUCCESS && error != ERROR_IO_PENDING && error != ERROR_MORE_DATA) return error;
    if (error == ERROR_IO_PENDING && WaitForSingleObject(io.hEvent, timeout) != WAIT_OBJECT_0) {
        CancelIoEx(file, &io);
        GetOverlappedResult(file, &io, &bytes, TRUE);
        return ERROR_TIMEOUT;
    }
    return GetOverlappedResult(file, &io, &bytes, FALSE) ? ERROR_SUCCESS : GetLastError();
}
inline DWORD write_message(HANDLE pipe, HANDLE event, std::string_view text, DWORD timeout) noexcept {
    OVERLAPPED io{}; io.hEvent = event;
    DWORD bytes{};
    const auto started = WriteFile(pipe, text.data(), static_cast<DWORD>(text.size()), nullptr, &io);
    const auto error = finish_io(pipe, io, started, timeout, bytes);
    return error == ERROR_SUCCESS && bytes != text.size() ? ERROR_WRITE_FAULT : error;
}
inline DWORD read_message(HANDLE pipe, HANDLE event, std::string& text, std::size_t limit, DWORD timeout) {
    text.clear();
    for (;;) {
        std::array<char, 16384> part;
        OVERLAPPED io{}; io.hEvent = event;
        DWORD bytes{};
        const auto started = ReadFile(pipe, part.data(), static_cast<DWORD>(part.size()), nullptr, &io);
        const auto error = finish_io(pipe, io, started, timeout, bytes);
        if (error != ERROR_SUCCESS && error != ERROR_MORE_DATA) return error;
        if (text.size() + bytes > limit) return ERROR_BUFFER_OVERFLOW;
        text.append(part.data(), bytes);
        if (error == ERROR_SUCCESS) return ERROR_SUCCESS;
    }
}

// True when the game answered "ok". reply is what followed the first line, or
// a description when the game could not be reached.
inline bool send_request(DWORD pid, std::string_view request, std::string& reply, DWORD timeout = 3000) {
    const auto name = pipe_name(pid);
    const auto deadline = GetTickCount64() + timeout;
    const auto failed = [&](DWORD error) {
        reply = error == ERROR_ACCESS_DENIED ? "The game runs as administrator; run this program as administrator too"
            : "The game did not answer (error " + std::to_string(error) + ")";
        return false;
    };
    HANDLE opened = INVALID_HANDLE_VALUE;
    for (;;) {
        // Identification only: whoever answers can never act as this user.
        opened = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (opened != INVALID_HANDLE_VALUE) break;
        const auto error = GetLastError(); const auto now = GetTickCount64();
        if (error != ERROR_PIPE_BUSY || now >= deadline) return failed(error);
        WaitNamedPipeW(name.c_str(), static_cast<DWORD>(deadline - now));
    }
    const Handle pipe(opened), event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ULONG server{};
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!GetNamedPipeServerProcessId(pipe.value, &server) || server != pid) return failed(ERROR_INVALID_OWNER);
    if (!event || !SetNamedPipeHandleState(pipe.value, &mode, nullptr, nullptr)) return failed(GetLastError());
    std::string text;
    auto error = write_message(pipe.value, event.value, request, timeout);
    if (error == ERROR_SUCCESS) error = read_message(pipe.value, event.value, text, 1U << 20, timeout);
    if (error != ERROR_SUCCESS) return failed(error);
    const auto line = text.find('\n');
    reply = line == text.npos ? std::string{} : text.substr(line + 1);
    return text.substr(0, line) == "ok";
}
}
