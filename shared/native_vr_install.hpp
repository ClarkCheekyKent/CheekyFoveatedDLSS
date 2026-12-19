#pragma once

#include <Windows.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace cheeky::native_vr {
inline constexpr wchar_t folder_name[] = L"CheekyFoveatedDLSS";
inline constexpr wchar_t marker_name[] = L"NativeVR.install";
inline constexpr wchar_t host_name[] = L"CheekyFoveatedDLSSHost.dll";
inline constexpr wchar_t runtime_name[] = L"CheekyFoveatedDLSSRuntime.dll";

struct Installation {
    std::filesystem::path executable;
    bool version_loader{};
    bool shared_runtime{};
    std::array<std::string, 3> hashes;

    const wchar_t* loader() const { return version_loader ? L"version.dll" : L"dxgi.dll"; }
    std::size_t file_count() const { return shared_runtime ? 1 : hashes.size(); }
    std::array<std::filesystem::path, 3> files(const std::filesystem::path& folder) const {
        return {folder / loader(), folder / folder_name / host_name, folder / folder_name / runtime_name};
    }
    bool matches(const std::filesystem::path& program) const {
        return CompareStringOrdinal(executable.c_str(), -1, program.filename().c_str(), -1, TRUE) == CSTR_EQUAL;
    }
};

inline std::filesystem::path marker(const std::filesystem::path& folder) { return folder / folder_name / marker_name; }

inline std::optional<Installation> read_installation(const std::filesystem::path& file) {
    const auto attributes = GetFileAttributesW(file.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return {};
    std::error_code error;
    if (std::filesystem::file_size(file, error) > 8192 || error) return {};
    std::ifstream in(file);
    std::string format, program, loader;
    if (!std::getline(in, format) || (format != "Cheeky Native VR 1" && format != "Cheeky Native VR 2") ||
        !std::getline(in, program) || program.empty() || program.find_first_of("/\\:\0", 0, 4) != program.npos ||
        !std::getline(in, loader) || (loader != "dxgi.dll" && loader != "version.dll")) return {};
    Installation install;
    try { install.executable = std::u8string(program.begin(), program.end()); }
    catch (const std::filesystem::filesystem_error&) { return {}; }
    install.version_loader = loader == "version.dll";
    install.shared_runtime = format == "Cheeky Native VR 2";
    for (std::size_t i = 0; i < install.file_count(); ++i) {
        auto& hash = install.hashes[i];
        if (!std::getline(in, hash) || hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != hash.npos) return {};
    }
    return install;
}

inline std::optional<Installation> installation_for(const std::filesystem::path& program) {
    if (program.empty()) return {};
    auto install = read_installation(marker(program.parent_path()));
    if (install && install->matches(program)) return install;
    return {};
}
inline bool manages(const std::filesystem::path& program) { return installation_for(program).has_value(); }
}
