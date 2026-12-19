#pragma once

#include "openvr.hpp"
#include "../shared/native_vr_install.hpp"
#include <deque>

namespace cheeky::companion {
inline std::filesystem::path companion_directory() {
    return module_file().parent_path();
}

enum class NativeVrChange { install, refresh, remove };

// Build the complete payload on the destination volume before publishing the loader.
struct NativeVrStage {
    std::filesystem::path folder;
    std::filesystem::path backup;
    ~NativeVrStage() {
        if (folder.empty()) return;
        for (const auto* name : {L"dxgi.dll", L"version.dll", native_vr::host_name, native_vr::runtime_name, native_vr::marker_name}) {
            DeleteFileW((folder / name).c_str());
            if (!backup.empty()) DeleteFileW((backup / name).c_str());
        }
        if (!backup.empty()) RemoveDirectoryW(backup.c_str());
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

inline DWORD change_native_vr_files(const std::filesystem::path& program, const std::filesystem::path& payload, NativeVrChange change) {
    const bool fresh = change == NativeVrChange::install, remove = change == NativeVrChange::remove;
    if (!program.is_absolute() || !valid_executable_name(program.filename().wstring()) || (fresh && !is_x64_file(program))) return ERROR_BAD_EXE_FORMAT;
    const auto folder = program.parent_path();
    const auto data = folder / native_vr::folder_name;
    const auto attributes = GetFileAttributesW(data.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)))
        return ERROR_FILE_EXISTS;
    const auto marker = native_vr::marker(folder);
    const auto installed = native_vr::read_installation(marker);
    if (!fresh && (!installed || !installed->matches(program))) return native_vr_file_exists(marker) ? ERROR_FILE_INVALID : ERROR_FILE_NOT_FOUND;
    if (fresh && native_vr_file_exists(marker)) return ERROR_ALREADY_EXISTS;
    auto install = installed.value_or(native_vr::Installation{program.filename(), native_vr_file_exists(folder / L"dxgi.dll"), true, {}});
    if (!remove && !install.shared_runtime) return ERROR_REVISION_MISMATCH;
    const auto files = install.files(folder);
    std::array<bool, 3> present{};
    if (!fresh) {
        for (std::size_t i = 0; i < install.file_count(); ++i) {
            if (!native_vr_file_exists(files[i])) continue;
            const auto flags = GetFileAttributesW(files[i].c_str());
            if (flags == INVALID_FILE_ATTRIBUTES) return last_error();
            if ((flags & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || sha256(read_file(files[i])) != install.hashes[i]) {
                if (remove) continue; // A game update or another mod now owns this name.
                return ERROR_FILE_INVALID;
            }
            present[i] = true;
        }
    } else {
        if (native_vr_file_exists(files[0])) return ERROR_FILE_EXISTS;
    }
    std::filesystem::path source;
    if (!remove) {
        if (payload.empty()) return ERROR_PATH_NOT_FOUND;
        for (const auto* name : {native_vr::host_name, native_vr::runtime_name})
            if (!native_vr_file_exists(payload / L"Host" / name)) return ERROR_MOD_NOT_FOUND;
        source = payload / L"NativeVR" / install.loader();
        if (!native_vr_file_exists(source)) return ERROR_MOD_NOT_FOUND;
        if (!is_x64_file(source)) return ERROR_BAD_EXE_FORMAT;
        install.hashes[0] = sha256(read_file(source));
        if (install.hashes[0].empty()) return ERROR_FILE_INVALID;
        if (installed && present[0] && installed->hashes[0] == install.hashes[0]) return ERROR_SUCCESS;
    }
    NativeVrStage stage;
    if (const auto error = stage.create(folder); error != ERROR_SUCCESS) return error;
    FileMoves moves;
    if (remove) {
        for (std::size_t i = 0; i < install.file_count(); ++i)
            if (present[i] && !moves.move(files[i], stage.folder / files[i].filename())) return last_error();
        if (!moves.move(marker, stage.folder / native_vr::marker_name)) return last_error();
        moves.keep();
        RemoveDirectoryW(data.c_str()); // Only when no other files are present.
        return ERROR_SUCCESS;
    }

    const auto staged_loader = stage.folder / install.loader();
    if (!CopyFileW(source.c_str(), staged_loader.c_str(), TRUE)) return last_error();
    if (sha256(read_file(staged_loader)) != install.hashes[0]) return ERROR_FILE_INVALID;
    const auto staged_marker = stage.folder / native_vr::marker_name;
    {
        std::ofstream out(staged_marker);
        const auto name = install.executable.u8string();
        out << "Cheeky Native VR 2\n" << std::string(name.begin(), name.end()) << '\n'
            << (install.version_loader ? "version.dll\n" : "dxgi.dll\n") << install.hashes[0] << '\n';
        out.close();
        if (!out) return ERROR_WRITE_FAULT;
    }
    if (attributes == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW(data.c_str(), nullptr)) return last_error();
    if (!fresh) {
        const auto backup = stage.folder / L"previous";
        if (!CreateDirectoryW(backup.c_str(), nullptr)) return last_error();
        stage.backup = backup;
        if (present[0] && !moves.move(files[0], backup / install.loader())) return last_error();
        if (!moves.move(marker, backup / native_vr::marker_name)) return last_error();
    }
    if (!moves.move(staged_marker, marker) || !moves.move(staged_loader, files[0])) return last_error();
    moves.keep();
    return ERROR_SUCCESS;
}

// Keep paths independently of the selected game, its executable name, and the
// current user's game list. Setup only uses this machine-wide list for batch maintenance.
inline constexpr wchar_t native_vr_registry[] = L"Software\\CheekyFoveatedDLSS\\NativeVR";
inline std::vector<std::filesystem::path> native_vr_registry_paths() {
    Key key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, native_vr_registry, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.value) != ERROR_SUCCESS) return {};
    std::vector<std::filesystem::path> paths;
    std::wstring name(16384, L'\0');
    for (DWORD index = 0;; ++index) {
        auto length = static_cast<DWORD>(name.size());
        const auto code = RegEnumValueW(key.value, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (code != ERROR_SUCCESS && code != ERROR_MORE_DATA) return paths;
        if (code == ERROR_SUCCESS) paths.emplace_back(std::wstring_view(name.data(), length));
    }
}

inline bool native_vr_tracked(const std::filesystem::path& program) {
    return RegGetValueW(HKEY_LOCAL_MACHINE, native_vr_registry, program.c_str(), RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

inline DWORD track_native_vr(const std::filesystem::path& program) {
    Key key;
    if (const auto code = RegCreateKeyExW(HKEY_LOCAL_MACHINE, native_vr_registry, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY,
            nullptr, &key.value, nullptr); code != ERROR_SUCCESS) return code;
    const DWORD value = 1;
    return RegSetValueExW(key.value, program.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

inline DWORD untrack_native_vr(const std::filesystem::path& program) {
    Key key;
    auto code = RegOpenKeyExW(HKEY_LOCAL_MACHINE, native_vr_registry, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.value);
    if (code == ERROR_SUCCESS) code = RegDeleteValueW(key.value, program.c_str());
    return code == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : code;
}

// Pin the real directories while Setup operates in them. A moved game is a
// missing installation, and a redirected directory must be inspected in Companion.
inline DWORD lock_native_vr_directories(const std::filesystem::path& folder, std::deque<Handle>& handles) {
    if (!folder.is_absolute() || folder != folder.lexically_normal()) return ERROR_INVALID_NAME;
    std::vector<std::filesystem::path> parents;
    for (auto place = folder; place != place.root_path(); place = place.parent_path()) parents.push_back(place);
    const auto lock = [&](const std::filesystem::path& path) {
        const auto& handle = handles.emplace_back(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!handle) return last_error();
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle.value, &info)) return last_error();
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return DWORD{ERROR_FILE_INVALID};
        return DWORD{ERROR_SUCCESS};
    };
    for (auto path = parents.rbegin(); path != parents.rend(); ++path)
        if (const auto code = lock(*path); code != ERROR_SUCCESS) return code;
    const auto data = folder / native_vr::folder_name;
    return native_vr_file_exists(data) ? lock(data) : ERROR_SUCCESS;
}

// Setup and Companion can be running in different sessions. Serialize changes
// to the inventory with the corresponding file transaction.
struct NativeVrOperation {
    Handle mutex{CreateMutexW(nullptr, FALSE, L"Global\\CheekyNativeVRMaintenance")};
    DWORD error{};
    NativeVrOperation() {
        if (!mutex) { error = last_error(); return; }
        const auto wait = WaitForSingleObject(mutex.value, 10000);
        if (wait == WAIT_TIMEOUT) error = ERROR_BUSY;
        else if (wait == WAIT_FAILED) error = last_error();
    }
    ~NativeVrOperation() { if (!error) ReleaseMutex(mutex.value); }
};

inline DWORD install_native_vr(const std::filesystem::path& program, const std::filesystem::path& payload) {
    const NativeVrOperation operation;
    if (operation.error) return operation.error;
    std::deque<Handle> directories;
    if (const auto error = lock_native_vr_directories(program.parent_path(), directories); error != ERROR_SUCCESS) return error;
    const bool tracked = native_vr_tracked(program);
    if (const auto error = track_native_vr(program); error != ERROR_SUCCESS) return error;
    const auto error = change_native_vr_files(program, payload, NativeVrChange::install);
    if (error != ERROR_SUCCESS && !tracked) untrack_native_vr(program);
    return error;
}

inline DWORD refresh_native_vr(const std::filesystem::path& program, const std::filesystem::path& payload) {
    if (!valid_executable_name(program.filename().wstring())) return ERROR_BAD_EXE_FORMAT;
    const NativeVrOperation operation;
    if (operation.error) return operation.error;
    std::deque<Handle> directories;
    const auto folder = program.parent_path();
    if (const auto error = lock_native_vr_directories(folder, directories); error != ERROR_SUCCESS) return error;
    const auto installed = native_vr::read_installation(native_vr::marker(folder));
    if (!installed || !installed->matches(program)) return ERROR_FILE_INVALID;
    if (!installed->shared_runtime) return ERROR_REVISION_MISMATCH;
    if (const auto error = track_native_vr(program); error != ERROR_SUCCESS) return error;
    return change_native_vr_files(program, payload, NativeVrChange::refresh);
}

inline bool native_vr_missing(DWORD error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

inline DWORD refresh_installed_native_vr(const std::filesystem::path& payload) {
    DWORD failed{};
    for (const auto& program : native_vr_registry_paths()) {
        const auto error = refresh_native_vr(program, payload);
        if (native_vr_missing(error)) untrack_native_vr(program);
        else if (error != ERROR_SUCCESS && error != ERROR_REVISION_MISMATCH) ++failed;
    }
    return failed;
}

inline DWORD remove_installed_native_vr(const std::filesystem::path& program) {
    if (!valid_executable_name(program.filename().wstring())) return ERROR_BAD_EXE_FORMAT;
    const NativeVrOperation operation;
    if (operation.error) return operation.error;
    const bool tracked = native_vr_tracked(program);
    Key key;
    if (tracked) {
        // Leave the installation intact if this process cannot update the inventory.
        const auto code = RegOpenKeyExW(HKEY_LOCAL_MACHINE, native_vr_registry, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.value);
        if (code != ERROR_SUCCESS) return code;
    }
    const auto folder = program.parent_path(), data = folder / native_vr::folder_name;
    std::deque<Handle> directories;
    auto error = lock_native_vr_directories(folder, directories);
    if (error == ERROR_SUCCESS) {
        const bool has_data = native_vr_file_exists(data);
        error = change_native_vr_files(program, {}, NativeVrChange::remove);
        if (error == ERROR_FILE_NOT_FOUND && tracked &&
            (native_vr_file_exists(data / native_vr::host_name) || native_vr_file_exists(data / native_vr::runtime_name)))
            return ERROR_FILE_INVALID;
        if (error == ERROR_SUCCESS && has_data) {
            directories.pop_back(); // Release the data directory so it can be removed if empty.
            RemoveDirectoryW(data.c_str());
        }
    }
    if (error != ERROR_SUCCESS && !native_vr_missing(error)) return error;
    if (!tracked) return ERROR_SUCCESS;
    const auto code = RegDeleteValueW(key.value, program.c_str());
    return code == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : code;
}

inline DWORD remove_all_native_vr() {
    DWORD failed{};
    for (const auto& program : native_vr_registry_paths())
        if (remove_installed_native_vr(program) != ERROR_SUCCESS) ++failed;
    return failed;
}
}
