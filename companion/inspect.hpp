#pragma once
// What the companion learns from a game's own files: its icon, and whether the
// game brings NVIDIA DLSS. Both are read away from the window's thread.
#include "games.hpp"
#include "openvr.hpp"
#include "swapper.hpp"
#include "ui/picture.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <wincodec.h>
#include <wrl/client.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace cheeky::companion {
// ---- The game's own DLSS ----
enum class GameDlss { unknown, none, found };
enum DlssPart : DWORD { dlss_upscaling = 1, dlss_frame_generation = 2, dlss_ray_reconstruction = 4, dlss_streamline = 8 };
struct DlssFiles {
    GameDlss state{};
    DWORD parts{};
    std::array<std::filesystem::path, 3> files; // Super Resolution, Ray Reconstruction, frame generation.
    std::array<FileVersion, 3> versions{};
    OpenVr vr; // Found on the same way through the game's folder.
    bool scan_complete{};
    bool original_openvr_backup{}, previous_opencomposite_backup{};
    void read_versions() { for (int kind = 0; kind < 3; ++kind) versions[kind] = files[kind].empty() ? FileVersion{} : file_version(files[kind]); }
};
inline constexpr const wchar_t* dlss_names[]{L"nvngx_dlss.dll", L"nvngx_dlssd.dll", fg_file};
// DLSS 5 files do not count: Cheeky's users put them there themselves.
inline DWORD dlss_part(const std::wstring& file) {
    const auto name = lower(file);
    if (name == L"nvngx_dlss.dll" || name == L"sl.dlss.dll") return dlss_upscaling;
    if (name == L"nvngx_dlssg.dll" || (name.starts_with(L"sl.dlss_g") && name.ends_with(L".dll"))) return dlss_frame_generation;
    if (name == L"nvngx_dlssd.dll" || name == L"sl.dlss_d.dll") return dlss_ray_reconstruction;
    return name == L"sl.interposer.dll" ? dlss_streamline : 0;
}
// The whole game, not only its program: Unreal Engine keeps DLSS in
// <game>\Engine\Plugins while the program is in <game>\<project>\Binaries\Win64.
inline std::filesystem::path game_folder(const std::filesystem::path& executable) {
    if (auto folder = steam_folder(executable); !folder.empty()) return folder;
    auto folder = executable.parent_path();
    const auto is_program_folder = [&] {
        const auto name = lower(folder.filename().wstring());
        for (const auto* known : {L"bin", L"bin64", L"binaries", L"x64", L"win64", L"wingdk"}) if (name == known) return true;
        return false;
    };
    while (is_program_folder() && folder.parent_path().has_relative_path()) folder = folder.parent_path();
    std::error_code error;
    if (folder.parent_path().has_relative_path() && std::filesystem::is_directory(folder.parent_path() / L"Engine", error)) folder = folder.parent_path();
    return folder;
}
// Unknown when the folder cannot be read or the search was cut short without a find.
// Of several copies, the one beside the program counts, or else the newest.
inline DlssFiles find_dlss(const std::filesystem::path& folder, const std::atomic<bool>& stop, const std::filesystem::path& beside = {}, std::chrono::milliseconds limit = std::chrono::seconds(20)) {
    namespace fs = std::filesystem;
    constexpr int deepest = 12;
    const auto end_time = std::chrono::steady_clock::now() + limit;
    std::error_code error;
    DlssFiles result;
    fs::recursive_directory_iterator entry(folder, fs::directory_options::skip_permission_denied, error), end;
    if (folder.empty() || error) return result;
    bool complete = true;
    add_usual_openvr(result.vr, folder, beside);
    for (; entry != end; entry.increment(error)) {
        if (error || stop || std::chrono::steady_clock::now() > end_time) { complete = false; break; }
        const auto name = entry->path().filename().wstring();
        std::error_code ignored;
        if (entry->is_directory(ignored)) {
            // Copies that belong to a mod say nothing about the game.
            const auto lowered = lower(name);
            if (entry.depth() >= deepest || lowered == L"cheekyfoveateddlss" || lowered == L"qvfr" || (lowered == L"internal" && lower(entry->path().parent_path().filename().wstring()) == L"extension")) entry.disable_recursion_pending();
        } else if (lower(name) == openvr_file) {
            add_openvr(result.vr, entry->path(), folder);
        } else if (is_openxr_file(lower(name))) {
            result.vr.openxr = true;
        } else if (const auto part = dlss_part(name)) {
            result.parts |= part;
            for (int kind = 0; kind < 3; ++kind) {
                auto& file = result.files[kind];
                if (lower(name) == dlss_names[kind] && (file.empty() || entry->path().parent_path() == beside ||
                        (file.parent_path() != beside && file_version(file) < file_version(entry->path())))) file = entry->path();
            }
        }
    }
    if (error) complete = false;
    result.read_versions();
    result.scan_complete = complete;
    result.state = result.parts ? GameDlss::found : complete ? GameDlss::none : GameDlss::unknown;
    return result;
}

// The store folder supplies the same file data without using an executable or its logs.
inline DlssFiles inspect_store_folder(const std::filesystem::path& folder, const std::atomic<bool>& stop,
                                     const Builds& builds = known_builds()) {
    if (!folder.is_absolute()) return {};
    std::error_code error;
    const auto root = std::filesystem::canonical(folder, error);
    if (error || !root.has_relative_path()) return {};
    std::filesystem::directory_iterator probe(root, error);
    if (error) return {};
    auto found = find_dlss(root, stop);
    // A usual search location or a backup can be a link out of the game folder.
    std::erase_if(found.vr.copies, [&](const auto& file) {
        const auto actual = std::filesystem::canonical(file, error);
        if (error || !in_install_folder(actual, root)) return true;
        for (const auto& path : {file, backup_of(file), other_build_of(file)}) {
            const auto attrs = GetFileAttributesW(path.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
        }
        return false;
    });
    read_openvr(found.vr, builds, true);
    for (const auto& file : found.vr.copies) {
        if (!is_opencomposite(read_file(file))) continue;
        found.original_openvr_backup |= is_original(backup_of(file));
        found.previous_opencomposite_backup |= is_opencomposite(read_file(other_build_of(file)));
    }
    return found;
}

enum class StoreOpenVrChange { install, update, switch_build, restore_original, restore_previous };
// Fresh installs use the original OpenVR copies. All other actions are scoped to libraries already using OpenComposite.
inline DWORD change_store_openvr_files(DlssFiles found, const std::filesystem::path& source,
                                       const Builds& builds, StoreOpenVrChange change) {
    if (!found.scan_complete || found.vr.managed) return ERROR_NOT_SUPPORTED;
    const bool install = change == StoreOpenVrChange::install;
    const bool previous = change == StoreOpenVrChange::restore_previous;
    const bool restore = previous || change == StoreOpenVrChange::restore_original;
    if (restore != source.empty()) return ERROR_INVALID_PARAMETER;
    if (install && found.vr.installed) return ERROR_NOT_SUPPORTED;
    auto& copies = found.vr.copies;
    std::erase_if(copies, [install](const auto& file) {
        return install ? !is_original(file) : !is_opencomposite(read_file(file));
    });
    if (copies.empty()) return ERROR_FILE_NOT_FOUND;
    if (!restore) return install_opencomposite(copies, source, builds, change == StoreOpenVrChange::switch_build);
    if (previous ? !found.previous_opencomposite_backup : !found.original_openvr_backup) return ERROR_FILE_NOT_FOUND;
    return roll_back_opencomposite(copies, builds, previous);
}

// Kept per game: the last result, what it was seen doing while it ran, and the user's choice.
inline constexpr wchar_t dlss_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Dlss";
inline std::wstring dlss_subkey(const std::wstring& executable) { return std::wstring(dlss_key) + L'\\' + lower(executable); }
inline DWORD dlss_number(const std::wstring& executable, const wchar_t* name) {
    DWORD value{}, bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, dlss_subkey(executable).c_str(), name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS ? value : 0;
}
inline bool dlss_flag(const std::wstring& executable, const wchar_t* name) { return dlss_number(executable, name) != 0; }
inline void set_dlss_flag(const std::wstring& executable, const wchar_t* name, DWORD value) {
    if (valid_executable_name(executable)) RegSetKeyValueW(HKEY_CURRENT_USER, dlss_subkey(executable).c_str(), name, REG_DWORD, &value, sizeof(value));
}
// Changes when the game is updated or moved, or files are added beside its program.
inline std::uint64_t dlss_stamp(const std::filesystem::path& executable) {
    std::error_code error;
    const auto program = std::filesystem::last_write_time(executable, error).time_since_epoch().count();
    if (error) return 0;
    const auto folder = std::filesystem::last_write_time(executable.parent_path(), error).time_since_epoch().count();
    constexpr std::uint64_t format = 6; // Of what is kept.
    return error ? 0 : format + static_cast<std::uint64_t>(program) * 31 + static_cast<std::uint64_t>(folder) + std::hash<std::wstring>{}(lower(executable.wstring()));
}
inline constexpr wchar_t switched_value[] = L"OpenCompositeSwitched", installed_value[] = L"OpenCompositeInstalled";
inline constexpr wchar_t store_openvr_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\StoreOpenComposite";
inline std::optional<bool> store_openvr_switch(const std::wstring& target) {
    if (target.empty()) return {};
    DWORD value{}, bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, store_openvr_key, target.c_str(), RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) return {};
    return value != 0;
}
inline void remember_store_openvr_switch(const std::wstring& target, bool switched) {
    if (target.empty()) return;
    const DWORD value = switched;
    RegSetKeyValueW(HKEY_CURRENT_USER, store_openvr_key, target.c_str(), REG_DWORD, &value, sizeof(value));
}
inline bool openvr_switched(const std::filesystem::path& program) {
    const auto name = lower(program.filename().wstring());
    if (const auto game = store_game_for(name); game && lower(game->program.wstring()) == lower(program.wstring()))
        if (const auto switched = store_openvr_switch(game->target)) return *switched;
    return dlss_flag(name, switched_value);
}
// The start of the last run in which Cheeky's layer was in the game and SteamVR was not. 0: none.
inline std::uint64_t openxr_time(const std::wstring& executable) {
    std::uint64_t value{};
    DWORD bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, dlss_subkey(executable).c_str(), L"OpenXrTime", RRF_RT_REG_QWORD, nullptr, &value, &bytes) == ERROR_SUCCESS ? value : 0;
}
// For a running game that has its own openvr_api.dll.
inline void note_openxr(const std::filesystem::path& executable, DWORD pid) {
    const auto name = executable.filename().wstring();
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    const auto started = process ? creation_time(process.value) : 0;
    if (!started || !valid_executable_name(name) || started <= openxr_time(name) || steamvr_time(steam_logs(), executable) >= started) return;
    RegSetKeyValueW(HKEY_CURRENT_USER, dlss_subkey(name).c_str(), L"OpenXrTime", REG_QWORD, &started, sizeof(started));
}
inline void read_openvr(DlssFiles& found, const std::filesystem::path& executable) {
    const auto name = executable.filename().wstring();
    std::error_code error;
    read_openvr(found.vr, known_builds(), openvr_switched(executable));
    const auto steamvr = steamvr_time(steam_logs(), executable);
    found.vr.seen = steamvr != 0;
    // The layer's log says that Cheeky was in it already. That counts without any OpenComposite, and
    // without SteamVR: a game that finds no headset there can go on to OpenXR.
    const bool replaced = dlss_flag(name, installed_value) || std::any_of(found.vr.copies.begin(), found.vr.copies.end(), [&](const auto& file) { return std::filesystem::exists(backup_of(file), error); });
    found.vr.works = std::filesystem::is_directory(uevr_folder(name), error) ||
        openxr_time(name) > steamvr || (!replaced && !steamvr && std::filesystem::exists(config_directory(lower(name)) / L"CheekyFoveatedDLSS-OpenXR.log", error));
}
inline DlssFiles game_dlss(const std::filesystem::path& executable, bool again, const std::atomic<bool>& stop) {
    const auto key = dlss_subkey(executable.filename().wstring());
    const auto stamp = dlss_stamp(executable);
    if (!stamp) return {};
    std::uint64_t saved{};
    DWORD parts{}, saved_bytes = sizeof(saved), parts_bytes = sizeof(parts);
    if (!again && RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Stamp", RRF_RT_REG_QWORD, nullptr, &saved, &saved_bytes) == ERROR_SUCCESS && saved == stamp &&
        RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Files", RRF_RT_REG_DWORD, nullptr, &parts, &parts_bytes) == ERROR_SUCCESS)
    {
        DlssFiles kept{parts ? GameDlss::found : dlss_flag(executable.filename().wstring(), L"Incomplete") ? GameDlss::unknown : GameDlss::none, parts};
        std::error_code error;
        bool there = true;
        for (int kind = 0; kind < 3; ++kind) {
            kept.files[kind] = registry_text(HKEY_CURRENT_USER, key.c_str(), dlss_names[kind]);
            there = there && (kept.files[kind].empty() || std::filesystem::exists(kept.files[kind], error));
        }
        kept.read_versions(); // Another tool may have replaced a file.
        const auto copies = registry_text(HKEY_CURRENT_USER, key.c_str(), L"OpenVr");
        for (std::size_t at = 0, to; at < copies.size(); at = to + 1) {
            to = std::min(copies.find(L'|', at), copies.size());
            kept.vr.copies.emplace_back(copies.substr(at, to - at));
        }
        kept.vr.game = dlss_flag(executable.filename().wstring(), L"OpenVrGame");
        kept.vr.openxr = dlss_flag(executable.filename().wstring(), L"OpenXrToo");
        kept.vr.libovr = dlss_flag(executable.filename().wstring(), L"LibOvrGame");
        kept.vr.managed = dlss_flag(executable.filename().wstring(), L"OpenVrManaged");
        read_openvr(kept, executable);
        if (there) return kept;
    }
    auto result = find_dlss(game_folder(executable), stop, executable.parent_path());
    read_program(result.vr, executable);
    read_openvr(result, executable);
    if (stop) return result;
    for (int kind = 0; kind < 3; ++kind) {
        const auto file = result.files[kind].wstring();
        RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), dlss_names[kind], REG_SZ, file.c_str(), static_cast<DWORD>((file.size() + 1) * sizeof(wchar_t)));
    }
    std::wstring copies; // No file name has a | in it.
    for (const auto& file : result.vr.copies) copies += (copies.empty() ? L"" : L"|") + file.wstring();
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"OpenVr", REG_SZ, copies.c_str(), static_cast<DWORD>((copies.size() + 1) * sizeof(wchar_t)));
    set_dlss_flag(executable.filename().wstring(), L"OpenVrGame", result.vr.game);
    set_dlss_flag(executable.filename().wstring(), L"OpenXrToo", result.vr.openxr);
    set_dlss_flag(executable.filename().wstring(), L"LibOvrGame", result.vr.libovr);
    set_dlss_flag(executable.filename().wstring(), L"OpenVrManaged", result.vr.managed);
    // A search that ran out of time is not repeated until something changes or the user asks.
    set_dlss_flag(executable.filename().wstring(), L"Incomplete", result.state == GameDlss::unknown);
    if (RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Files", REG_DWORD, &result.parts, sizeof(result.parts)) == ERROR_SUCCESS)
        RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Stamp", REG_QWORD, &stamp, sizeof(stamp));
    return result;
}

// ---- The game's icon ----
using ui::Picture;
using Microsoft::WRL::ComPtr;
// Width of the largest image in the program's first icon, which Windows shows for it. 0: no icon.
inline int icon_size(const std::filesystem::path& executable) {
    const auto module = LoadLibraryExW(executable.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!module) return 0;
    int largest{};
    EnumResourceNamesW(module, MAKEINTRESOURCEW(14), [](HMODULE file, LPCWSTR type, LPWSTR name, LONG_PTR result) -> BOOL { // RT_GROUP_ICON
        const auto resource = FindResourceW(file, name, type);
        const auto memory = resource ? LoadResource(file, resource) : nullptr;
        const auto* data = memory ? static_cast<const BYTE*>(LockResource(memory)) : nullptr;
        const DWORD bytes = data ? SizeofResource(file, resource) : 0;
        const int count = bytes >= 6 ? data[4] | data[5] << 8 : 0;
        for (int i = 0; i < count && 6U + 14U * (i + 1) <= bytes; ++i) // A width of 0 means 256.
            *reinterpret_cast<int*>(result) = std::max(*reinterpret_cast<int*>(result), data[6 + 14 * i] ? static_cast<int>(data[6 + 14 * i]) : 256);
        return FALSE;
    }, reinterpret_cast<LONG_PTR>(&largest));
    FreeLibrary(module);
    return largest;
}
inline std::shared_ptr<const Picture> picture_from(IWICImagingFactory* factory, IWICBitmapSource* source) {
    ComPtr<IWICFormatConverter> converted;
    UINT width{}, height{};
    if (!source || FAILED(source->GetSize(&width, &height)) || !width || width != height || width > 512 || FAILED(factory->CreateFormatConverter(&converted)) ||
        FAILED(converted->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    auto picture = std::make_shared<Picture>();
    picture->size = width;
    picture->pixels.resize(std::size_t{width} * width);
    if (FAILED(converted->CopyPixels(nullptr, width * 4, width * width * 4, reinterpret_cast<BYTE*>(picture->pixels.data())))) return {};
    return picture;
}
// A logo drawn for a colored tile: on that color, without its empty border.
inline std::shared_ptr<const Picture> on_tile(const Picture& logo, std::uint32_t color) {
    const int size = static_cast<int>(logo.size);
    const auto at = [&](int x, int y) { return x >= 0 && y >= 0 && x < size && y < size ? logo.pixels[static_cast<std::size_t>(y) * size + x] : 0U; };
    int left = size, top = size, right = -1, bottom = -1;
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x)
        if (at(x, y) >> 24 > 32) { left = std::min(left, x); right = std::max(right, x); top = std::min(top, y); bottom = std::max(bottom, y); }
    if (right < 0) return {};
    const int used = std::max(right - left, bottom - top) + 1, side = used + used / 8, from_x = (left + right + 1 - side) / 2, from_y = (top + bottom + 1 - side) / 2;
    auto tile = std::make_shared<Picture>();
    tile->size = static_cast<decltype(tile->size)>(side);
    tile->pixels.resize(static_cast<std::size_t>(side) * side);
    for (int y = 0; y < side; ++y) for (int x = 0; x < side; ++x) {
        const std::uint32_t pixel = at(from_x + x, from_y + y), rest = 255 - (pixel >> 24); // Premultiplied.
        std::uint32_t out = 0xff000000U;
        for (const int shift : {0, 8, 16}) out |= std::min(255U, (pixel >> shift & 255U) + (color >> shift & 255U) * rest / 255U) << shift;
        tile->pixels[static_cast<std::size_t>(y) * side + x] = out;
    }
    return tile;
}
// Kept as icon.png in the game's settings folder, so it stays when the game's drive is away.
inline std::shared_ptr<const Picture> game_icon(const std::filesystem::path& executable) {
    namespace fs = std::filesystem;
    ComPtr<IWICImagingFactory> factory;
    const auto directory = config_directory(executable);
    if (directory.empty() || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return {};
    const auto saved = directory / L"icon.png";
    std::error_code missing, unsaved, ignored;
    const auto program_time = fs::last_write_time(executable, missing), saved_time = fs::last_write_time(saved, unsaved);
    if (!unsaved && (missing || saved_time >= program_time)) {
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(factory->CreateDecoderFromFilename(saved.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) && SUCCEEDED(decoder->GetFrame(0, &frame)))
            if (auto picture = picture_from(factory.Get(), frame.Get())) return picture;
    }
    const int size = missing ? 0 : icon_size(executable);
    HICON icon{};
    if (!size) // Xbox app games cannot be read, but have their logo beside them.
        for (const auto* name : {L"Square150x150Logo", L"Square44x44Logo"}) {
            ComPtr<IWICBitmapDecoder> decoder;
            ComPtr<IWICBitmapFrameDecode> frame;
            const auto logo = xbox_config(executable.parent_path(), L"ShellVisuals", name);
            if (!logo.empty() && SUCCEEDED(factory->CreateDecoderFromFilename((executable.parent_path() / logo).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) && SUCCEEDED(decoder->GetFrame(0, &frame)))
                if (const auto picture = picture_from(factory.Get(), frame.Get())) {
                    const auto color = xbox_config(executable.parent_path(), L"ShellVisuals", L"BackgroundColor");
                    return on_tile(*picture, color.size() == 7 && color[0] == L'#' ? std::wcstoul(color.c_str() + 1, nullptr, 16) : 0);
                }
        }
    if (!size || PrivateExtractIconsW(executable.c_str(), 0, size, size, &icon, nullptr, 1, 0) != 1 || !icon) return {};
    ComPtr<IWICBitmap> bitmap;
    factory->CreateBitmapFromHICON(icon, &bitmap);
    DestroyIcon(icon);
    auto picture = picture_from(factory.Get(), bitmap.Get());
    if (!picture) return {};
    // Best effort: without the copy, the icon is read from the game again.
    fs::create_directories(directory, ignored);
    const auto temporary = directory / L"icon.png.new";
    const auto save = [&] {
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        auto format = GUID_WICPixelFormat32bppBGRA;
        return SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(temporary.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) && SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(size, size)) &&
            SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WriteSource(bitmap.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    };
    if (!save() || !MoveFileExW(temporary.c_str(), saved.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temporary.c_str());
    return picture;
}

// ---- Away from the window's thread ----
// Posts each result as a Finding that the window takes over.
struct Finding {
    std::wstring executable;
    std::shared_ptr<const Picture> icon;
    std::optional<DlssFiles> dlss; // Absent: this is about the icon.
    std::wstring swapper;          // What opens DLSS Swapper, with `dlss`.
};
class Inspector {
public:
    Inspector(HWND window, UINT message) : window_(window), message_(message), thread_([this] { run(); }) {}
    ~Inspector() {
        stop_ = true;
        { std::lock_guard lock(mutex_); }
        wake_.notify_all();
        thread_.join();
    }
    void icon(const std::filesystem::path& program) { add({program, false, false}, true); }
    void dlss(const std::filesystem::path& program, bool again) { add({program, true, again}, false); }
    void store_folder(const std::wstring& selection, const std::filesystem::path& folder) { add({folder, true, true, selection}, false); }

private:
    struct Job { std::filesystem::path path; bool dlss{}, again{}; std::wstring store_selection{}; };
    void add(Job job, bool first) { // Icons are quick, so they never wait behind a search.
        { std::lock_guard lock(mutex_); if (first) jobs_.push_front(std::move(job)); else jobs_.push_back(std::move(job)); }
        wake_.notify_all();
    }
    void run() {
        const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
                if (stop_) break;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            auto finding = std::make_unique<Finding>(Finding{job.store_selection.empty() ? lower(job.path.filename().wstring()) : job.store_selection, {}, {}, {}});
            if (job.dlss) finding->dlss.emplace();
            try {
                if (job.dlss) {
                    finding->swapper = find_swapper();
                    finding->dlss = job.store_selection.empty() ? game_dlss(job.path, job.again, stop_)
                        : inspect_store_folder(job.path, stop_);
                } else finding->icon = game_icon(job.path);
            } catch (const std::exception&) {}
            if (!stop_ && PostMessageW(window_, message_, 0, reinterpret_cast<LPARAM>(finding.get()))) finding.release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    }

    HWND window_{};
    UINT message_{};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    std::atomic<bool> stop_{};
    std::thread thread_; // Last: it uses everything above.
};
}
