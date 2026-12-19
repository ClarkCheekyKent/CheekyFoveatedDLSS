#pragma once

#include "openvr.hpp"
#include "../shared/native_vr_install.hpp"

namespace cheeky::companion {
inline std::filesystem::path companion_directory() {
    std::wstring module(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    if (!length || length >= module.size()) return {};
    module.resize(length);
    return std::filesystem::path(module).parent_path();
}

// Build the complete payload on the destination volume before publishing the loader.
struct NativeVrStage {
    std::filesystem::path folder;
    ~NativeVrStage() {
        if (folder.empty()) return;
        for (const auto* name : {L"dxgi.dll", L"version.dll", native_vr::host_name, native_vr::runtime_name, native_vr::marker_name})
            DeleteFileW((folder / name).c_str());
        RemoveDirectoryW(folder.c_str());
    }
    DWORD create(const std::filesystem::path& parent) {
        auto path = parent / (L".CheekyNativeVR-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        if (!CreateDirectoryW(path.c_str(), nullptr)) return last_error();
        folder = std::move(path);
        return ERROR_SUCCESS;
    }
};

inline bool native_vr_file_exists(const std::filesystem::path& file) {
    const auto attributes = GetFileAttributesW(file.c_str());
    // Unknown or inaccessible paths count as occupied.
    if (attributes != INVALID_FILE_ATTRIBUTES) return true;
    const auto error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

inline DWORD change_native_vr_files(const std::filesystem::path& program, const std::filesystem::path& payload, bool remove) {
    if (!program.is_absolute() || !valid_executable_name(lower(program.filename().wstring())) || !is_x64_file(program)) return ERROR_BAD_EXE_FORMAT;
    const auto folder = program.parent_path();
    const auto data = folder / native_vr::folder_name;
    const auto attributes = GetFileAttributesW(data.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)))
        return ERROR_FILE_EXISTS;
    const auto marker = native_vr::marker(folder);
    const auto installed = native_vr::read_installation(marker);
    if (remove && (!installed || !installed->matches(program))) return ERROR_FILE_NOT_FOUND;
    if (!remove && native_vr_file_exists(marker)) return ERROR_ALREADY_EXISTS;
    auto install = installed.value_or(native_vr::Installation{program.filename(), native_vr_file_exists(folder / L"dxgi.dll"), {}});
    const auto files = install.files(folder);
    if (remove) {
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (!native_vr_file_exists(files[i])) continue;
            const auto flags = GetFileAttributesW(files[i].c_str());
            if (flags == INVALID_FILE_ATTRIBUTES) return last_error();
            if ((flags & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || sha256(read_file(files[i])) != install.hashes[i])
                return ERROR_FILE_INVALID;
        }
    } else {
        for (const auto& file : files) if (native_vr_file_exists(file)) return ERROR_FILE_EXISTS;
        if (payload.empty()) return ERROR_PATH_NOT_FOUND;
    }
    NativeVrStage stage;
    if (const auto error = stage.create(folder); error != ERROR_SUCCESS) return error;
    FileMoves moves;
    if (remove) {
        for (const auto& file : files)
            if (native_vr_file_exists(file) && !moves.move(file, stage.folder / file.filename())) return last_error();
        if (!moves.move(marker, stage.folder / native_vr::marker_name)) return last_error();
        moves.keep();
        RemoveDirectoryW(data.c_str()); // Only when no other files are present.
        return ERROR_SUCCESS;
    }

    const std::array sources{payload / L"NativeVR" / install.loader(), payload / L"Host" / native_vr::host_name,
        payload / L"Host" / native_vr::runtime_name};
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto staged = stage.folder / files[i].filename();
        if (!native_vr_file_exists(sources[i])) return ERROR_MOD_NOT_FOUND;
        if (!is_x64_file(sources[i])) return ERROR_BAD_EXE_FORMAT;
        if (!CopyFileW(sources[i].c_str(), staged.c_str(), TRUE)) return last_error();
        install.hashes[i] = sha256(read_file(staged));
        if (install.hashes[i].empty()) return ERROR_FILE_INVALID;
    }
    const auto staged_marker = stage.folder / native_vr::marker_name;
    {
        std::ofstream out(staged_marker);
        const auto name = install.executable.u8string();
        out << "Cheeky Native VR 1\n" << std::string(name.begin(), name.end()) << '\n'
            << (install.version_loader ? "version.dll\n" : "dxgi.dll\n");
        for (const auto& hash : install.hashes) out << hash << '\n';
        out.close();
        if (!out) return ERROR_WRITE_FAULT;
    }
    if (attributes == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW(data.c_str(), nullptr)) return last_error();
    for (std::size_t i = 1; i < files.size(); ++i)
        if (!moves.move(stage.folder / files[i].filename(), files[i])) return last_error();
    if (!moves.move(staged_marker, marker) || !moves.move(stage.folder / files[0].filename(), files[0])) return last_error();
    moves.keep();
    return ERROR_SUCCESS;
}
}
