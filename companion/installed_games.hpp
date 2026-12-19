#pragma once
// Installed titles only. Finding a launch target does not require opening a game.
#include "launch.hpp"
#include "uevr_scan.hpp"
#include "json.hpp"
#include <shlobj.h>
#include <map>
#include <sstream>

namespace cheeky::companion {
enum class Store { all, steam, epic, xbox };
struct InstalledGame {
    StoreGame game;
    Store store;
    std::filesystem::path art;
    std::shared_ptr<const ui::Picture> icon{};
    std::filesystem::path uevr{};
};

inline std::string store_file(const std::filesystem::path& path, std::size_t limit = 4 * 1024 * 1024, bool tail = false) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (length <= 0 || (!tail && length > static_cast<std::streamoff>(limit))) return {};
    const auto size = std::min(static_cast<std::streamoff>(length), static_cast<std::streamoff>(limit));
    std::string data(static_cast<std::size_t>(size), '\0');
    file.seekg(length - size);
    if (!file.read(data.data(), size)) return {};
    return data;
}

inline std::filesystem::path installed_program(const std::filesystem::path& folder, const std::filesystem::path& relative) {
    if (relative.empty() || relative.has_root_path()) return {};
    const auto program = (folder / relative).lexically_normal();
    std::error_code error;
    return in_install_folder(program, folder) && valid_executable_name(program.filename().wstring()) &&
        std::filesystem::is_regular_file(program, error) ? program : std::filesystem::path{};
}

inline bool catalog_id(std::string_view text) {
    return !text.empty() && text.size() <= 128 && std::ranges::all_of(text, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

inline std::set<std::filesystem::path> steam_libraries(const std::filesystem::path& root) {
    if (!root.is_absolute()) return {};
    std::set<std::filesystem::path> result{lower(root.lexically_normal().wstring())};
    // The paths can appear on any drive. Each "path" line belongs to one Steam library.
    std::istringstream file(store_file(root / L"steamapps" / L"libraryfolders.vdf"));
    std::string line;
    while (std::getline(file, line)) {
        const std::filesystem::path library = wide(acf_value(line, "path"));
        if (library.is_absolute()) result.insert(lower(library.lexically_normal().wstring()));
    }
    return result;
}

// Histories are hints for an already played game. More than one recorded program
// is ambiguous, even when one was listed more recently.
inline std::map<std::wstring, std::set<std::filesystem::path>> steam_program_history(const std::filesystem::path& steam) {
    std::map<std::wstring, std::set<std::filesystem::path>> result;
    for (const auto* log : {L"gameprocess_log.previous.txt", L"gameprocess_log.txt"}) {
        std::istringstream file(store_file(steam / L"logs" / log, 2 * 1024 * 1024, true));
        for (std::string line; std::getline(file, line);) {
            const auto app = line.find("AppID ");
            if (app == line.npos) continue;
            const auto id_start = app + 6;
            const auto id_end = line.find_first_not_of("0123456789", id_start);
            const auto quote = line.find('"', id_end);
            if (id_end <= id_start || quote == line.npos) continue;
            const auto start = line.find_first_not_of('"', quote);
            if (start == line.npos) continue;
            const auto end = line.find(".exe", start);
            if (end == line.npos) continue;
            const std::filesystem::path path = wide(line.substr(start, end + 4 - start));
            if (path.is_absolute()) result[wide(line.substr(id_start, id_end - id_start))].insert(lower(path.lexically_normal().wstring()));
        }
    }
    return result;
}

inline std::filesystem::path steam_art(const std::filesystem::path& steam, const std::wstring& id) {
    const auto cache = steam / L"appcache" / L"librarycache";
    std::error_code error;
    for (std::filesystem::directory_iterator entry(cache / id, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().stem().wstring();
        if (name.size() == 40 && std::ranges::all_of(name, [](wchar_t c) { return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'); }))
            return entry->path();
    }
    return cache / (id + L"_icon.jpg");
}

inline void find_steam_games(std::vector<InstalledGame>& games, const std::filesystem::path& steam, const std::atomic<bool>& stop) {
    const auto libraries = steam_libraries(steam);
    if (libraries.empty()) return;
    const auto history = steam_program_history(steam);
    for (const auto& library : libraries) {
        const auto apps = library / L"steamapps";
        std::error_code error;
        for (std::filesystem::directory_iterator entry(apps, error), end; !stop && !error && entry != end; entry.increment(error)) {
            const auto name = lower(entry->path().filename().wstring());
            if (!name.starts_with(L"appmanifest_") || !name.ends_with(L".acf")) continue;
            const auto manifest = store_file(entry->path());
            const auto id = wide(acf_value(manifest, "appid"));
            if (name != L"appmanifest_" + id + L".acf" || id.empty() || id.find_first_not_of(L"0123456789") != id.npos ||
                id == L"228980" || id == L"250820" || id == L"2580190" || id == L"1494460") continue;
            const auto directory = std::filesystem::path(wide(acf_value(manifest, "installdir")));
            const auto title = wide(acf_value(manifest, "name"));
            const auto folder = apps / L"common" / directory;
            if (directory.empty() || directory.has_parent_path() || directory == L"." || directory == L".." || title.empty() ||
                !std::filesystem::is_directory(folder, error)) { error.clear(); continue; }
            const auto flags = acf_value(manifest, "StateFlags");
            if (!flags.empty() && !(std::strtoul(flags.c_str(), nullptr, 10) & 4)) continue;

            std::set<std::filesystem::path> programs;
            if (const auto ran = history.find(id); ran != history.end()) {
                for (const auto& path : ran->second) {
                    if (!in_install_folder(path, folder) || !std::filesystem::is_regular_file(path, error)) continue;
                    const auto real = unreal_bootstrap_program(path);
                    programs.insert(real.empty() ? path : real);
                }
            }
            error.clear();
            games.push_back({{L"steam://rungameid/" + id, title, folder, {}, programs.size() == 1 ? *programs.begin() : std::filesystem::path{}},
                Store::steam, steam_art(steam, id)});
        }
    }
}

inline std::optional<InstalledGame> epic_game(std::string_view manifest) {
    const auto value = [&](std::string_view key) { return json_text(json_member(manifest, key)); };
    const auto app = value("AppName"), main = value("MainGameAppName"), space = value("CatalogNamespace"), item = value("CatalogItemId");
    if (!catalog_id(app) || !catalog_id(space) || !catalog_id(item) || (!main.empty() && app != main) ||
        json_member(manifest, "bIsIncompleteInstall") == "true" ||
        json_member(manifest, "AppCategories").find("\"games\"") == std::string_view::npos) return {};
    const std::filesystem::path folder = wide(value("InstallLocation"));
    const auto title = wide(value("DisplayName"));
    std::error_code error;
    if (!folder.is_absolute() || title.empty() || !std::filesystem::is_directory(folder, error)) return {};
    const auto launcher = installed_program(folder, wide(value("LaunchExecutable")));
    const auto real = launcher.empty() ? std::filesystem::path{} : real_program(launcher);
    return InstalledGame{{L"com.epicgames.launcher://apps/" + wide(space + "%3A" + item + "%3A" + app) + L"?action=launch&silent=true",
        title, folder, {}, real.empty() ? launcher : real}, Store::epic, {}};
}

inline void find_epic_games(std::vector<InstalledGame>& games, const std::filesystem::path& manifests, const std::atomic<bool>& stop) {
    std::error_code error;
    for (std::filesystem::directory_iterator entry(manifests, error), end; !stop && !error && entry != end; entry.increment(error))
        if (lower(entry->path().extension().wstring()) == L".item") if (auto game = epic_game(store_file(entry->path()))) games.push_back(std::move(*game));
}

inline std::map<std::wstring, std::filesystem::path> xbox_install_folders(const std::atomic<bool>& stop) {
    std::map<std::wstring, std::filesystem::path> folders;
    const auto drives = GetLogicalDrives();
    for (unsigned index = 0; index < 26 && !stop; ++index) {
        if (!(drives & (1U << index))) continue;
        const std::filesystem::path drive(std::wstring(1, static_cast<wchar_t>(L'A' + index)) + L":\\");
        const auto type = GetDriveTypeW(drive.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        const auto marker = store_file(drive / L".GamingRoot", 32768);
        std::wstring name;
        if (marker.size() >= 10 && marker.starts_with("RGBX")) {
            for (std::size_t at = 8; at + 1 < marker.size(); at += 2) {
                const auto character = static_cast<wchar_t>(static_cast<unsigned char>(marker[at]) |
                    static_cast<unsigned>(static_cast<unsigned char>(marker[at + 1])) << 8);
                if (!character) break;
                name += character;
            }
        }
        const std::filesystem::path root = (drive / (name.empty() ? L"XboxGames" : name)).lexically_normal();
        if (root == drive || root.root_path() != drive) continue;
        std::error_code error;
        for (std::filesystem::directory_iterator entry(root, error), end; !stop && !error && entry != end; entry.increment(error)) {
            const auto content = entry->path() / L"Content";
            if (const auto family = xbox_package_family(content); !family.empty()) folders[lower(family)] = content;
        }
    }
    return folders;
}

inline std::vector<std::filesystem::path> package_folders(const std::wstring& family) {
    std::vector<std::filesystem::path> paths;
    UINT32 count{}, length{};
    if (GetPackagesByPackageFamily(family.c_str(), &count, nullptr, &length, nullptr) != ERROR_INSUFFICIENT_BUFFER || !count) return paths;
    std::vector<PWSTR> names(count);
    std::vector<wchar_t> buffer(length);
    if (GetPackagesByPackageFamily(family.c_str(), &count, names.data(), &length, buffer.data()) != ERROR_SUCCESS) return paths;
    for (UINT32 i = 0; i < count; ++i) {
        UINT32 size{};
        if (GetPackagePathByFullName(names[i], &size, nullptr) != ERROR_INSUFFICIENT_BUFFER) continue;
        std::wstring path(size, L'\0');
        if (GetPackagePathByFullName(names[i], &size, path.data()) == ERROR_SUCCESS) {
            path.resize(size - 1);
            paths.emplace_back(std::move(path));
        }
    }
    return paths;
}

inline void find_xbox_games(std::vector<InstalledGame>& games, const std::atomic<bool>& stop) {
    auto apps = start_menu_apps();
    const auto content = xbox_install_folders(stop);
    for (const auto& [application, title] : apps) {
        if (stop) return;
        const auto bang = application.find(L'!');
        if (bang == application.npos || !bang || title.empty()) continue;
        const auto family = application.substr(0, bang), id = application.substr(bang + 1);
        auto paths = package_folders(family);
        if (const auto found = content.find(lower(family)); found != content.end()) paths.insert(paths.begin(), found->second);
        for (const auto& directory : paths) {
            const auto name = xbox_config(directory, L"Executable", L"Name", {}, id);
            const auto registered = xml_attribute(directory / L"AppxManifest.xml", L"Application", L"Executable", L"Id", id);
            if (name.empty() && lower(registered) != xbox_helper) continue;
            const auto launcher = installed_program(directory, name);
            const auto real = launcher.empty() ? std::filesystem::path{} : unreal_bootstrap_program(launcher);
            auto program = real.empty() ? launcher : real;
            if (lower(program.filename().wstring()) == xbox_helper) program.clear();
            const auto art = xbox_config(directory, L"ShellVisuals", L"Square150x150Logo");
            games.push_back({{L"shell:AppsFolder\\" + application, title, directory, family, program}, Store::xbox, directory / art});
            break;
        }
    }
}

// An existing UEVR log can name the actual game before it runs with Cheeky.
inline void match_store_uevr(InstalledGame& title, const std::vector<UevrGame>& profiles) {
    if (const auto* found = find_store_uevr(title.game, profiles)) {
        title.game.program = found->program;
        title.uevr = found->profile;
    }
}

inline bool already_added(const StoreGame& title, const std::vector<Game>& library) {
    return std::ranges::any_of(library, [&](const Game& game) {
        if (!game.store_target.empty() && lower(game.store_target) == lower(title.target)) return true;
        if (!title.program.empty() && game.executable == lower(title.program.filename().wstring())) return true;
        return game.store_target.empty() && !game.path.empty() && in_install_folder(game.path, title.folder);
    });
}

inline std::shared_ptr<const ui::Picture> store_icon(IWICImagingFactory* factory, const InstalledGame& title) {
    if (!factory) return {};
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (!title.art.empty() && SUCCEEDED(factory->CreateDecoderFromFilename(title.art.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame))) if (auto picture = picture_from(factory, frame.Get())) return picture;
    if (title.game.program.empty()) return {};
    HICON icon{};
    const auto size = icon_size(title.game.program);
    if (!size || PrivateExtractIconsW(title.game.program.c_str(), 0, size, size, &icon, nullptr, 1, 0) != 1 || !icon) return {};
    ComPtr<IWICBitmap> bitmap;
    factory->CreateBitmapFromHICON(icon, &bitmap);
    DestroyIcon(icon);
    return picture_from(factory, bitmap.Get());
}

inline std::vector<InstalledGame> find_installed_games(const std::atomic<bool>& stop, const std::vector<Game>& library) {
    std::vector<InstalledGame> games;
    find_steam_games(games, registry_text(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"), stop);
    wchar_t* data{};
    if (!stop && SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &data))) {
        const auto folder = std::filesystem::path(data) / L"Epic" / L"EpicGamesLauncher" / L"Data" / L"Manifests";
        CoTaskMemFree(data);
        find_epic_games(games, folder, stop);
    }
    if (!stop) {
        find_xbox_games(games, stop);
        if (!stop) {
            const auto profiles = scan_uevr(uevr_root());
            for (auto& title : games) match_store_uevr(title, profiles);
        }
    }
    std::set<std::wstring> seen;
    std::erase_if(games, [&](const auto& title) { return already_added(title.game, library) || !seen.insert(lower(title.game.target)).second; });
    std::ranges::sort(games, [](const auto& left, const auto& right) { return lower(left.game.title) < lower(right.game.title); });
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    for (auto& title : games) {
        if (stop) break;
        title.icon = store_icon(factory.Get(), title);
    }
    return games;
}
}
