#pragma once
// The DLSS files this process has loaded: the game's, NVIDIA's shared updates
// and the one Cheeky's own frame generation uses.
#include "../src/ngx_runtime_discovery.hpp"
#include "settings_io.hpp"
#include <Windows.h>
#include <Psapi.h>
#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace cheeky::foveated_dlss {
// "0.0.0.0" when unknown.
inline std::string module_version(const std::wstring& path) {
    DWORD ignored{};
    std::vector<BYTE> data(GetFileVersionInfoSizeW(path.c_str(), &ignored));
    VS_FIXEDFILEINFO* info{};
    UINT length{};
    if (data.empty() || !GetFileVersionInfoW(path.c_str(), 0, static_cast<DWORD>(data.size()), data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || length < sizeof(*info)) return "0.0.0.0";
    char text[64]{};
    sprintf_s(text, "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    return text;
}
// [{"kind":"sr|rr|fg","version":"310.9.16.0","path":"..."}]
inline std::string read_dlss_files() {
    static std::map<std::wstring, std::string> versions; // Read from disk once.
    std::vector<HMODULE> modules(2048);
    DWORD bytes{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes)) return "[]";
    modules.resize((std::min<std::size_t>)(modules.size(), bytes / sizeof(HMODULE)));
    std::vector<wchar_t> name(32768);
    std::string out = "[";
    for (const auto module : modules) {
        const auto length = GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
        if (!length || length >= name.size()) continue;
        const std::wstring path(name.data(), length);
        const char* kind = is_dlss_sr_runtime_path(path) ? "sr" : is_dlss_rr_runtime_path(path) ? "rr" : is_dlss_fg_runtime_path(path) ? "fg" : nullptr;
        if (!kind) continue;
        auto known = versions.find(path);
        if (known == versions.end()) known = versions.emplace(path, module_version(path)).first;
        const auto wide_length = static_cast<int>(path.size());
        std::string text(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, path.c_str(), wide_length, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), wide_length, text.data(), static_cast<int>(text.size()), nullptr, nullptr);
        out += std::string(out.size() > 1 ? "," : "") + "{\"kind\":\"" + kind + "\",\"version\":\"" + known->second + "\",\"path\":\"" + json_escape(text) + "\"}";
    }
    return out + "]";
}
// Looks again every 2 s at most, however often the status is read.
inline std::string dlss_files_json() {
    static std::mutex mutex;
    static std::string files;
    static ULONGLONG read_at{};
    const std::lock_guard lock(mutex);
    if (const auto now = GetTickCount64(); files.empty() || now - read_at >= 2000) { files = read_dlss_files(); read_at = now; }
    return files;
}
}
