#pragma once
// Looks for a newer Cheeky on GitHub and, when the user asks, gets its Companion
// installer. The rules follow Sim-QVFR's launcher by Williem3
// (src/launcher/update_check.cpp and install.cpp); see THIRD-PARTY.txt.
#include "json.hpp"
#include "nvidia_files.hpp"
#include "openvr.hpp"
#include "../shared/version.h"
#include <optional>
#include <shellapi.h>

namespace cheeky::companion {
inline constexpr wchar_t releases_host[] = L"api.github.com", downloads_host[] = L"github.com";
inline constexpr std::string_view release_site = "https://github.com";
inline constexpr wchar_t installer_filename[] = L"CheekyCompanionSetup.exe";
enum class Asset { none, zip, file }; // A file of its own is better than one in a ZIP.
struct Project {
    const wchar_t* releases;
    std::string_view pages;
    Asset (*asset)(std::string_view name);
};
inline constexpr Project cheeky_project{L"/repos/ClarkCheekyKent/CheekyFoveatedDLSS/releases?per_page=100", "https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/releases/", [](std::string_view name) {
    return (name.starts_with("CheekyCompanionSetup") || name.starts_with("CheekyOpenXRSetup")) && name.ends_with(".exe") ? Asset::file
        : name.starts_with("CheekyFoveatedDLSS-") && name.find("-Standalone") != name.npos && name.ends_with(".zip") ? Asset::zip : Asset::none; }};
inline constexpr Project opencomposite_project{L"/repos/ClarkCheekyKent/OpenComposite/releases?per_page=100", "https://github.com/ClarkCheekyKent/OpenComposite/releases/",
    [](std::string_view name) { return name == "openvr_api-x64.dll" ? Asset::file : Asset::none; }};
inline constexpr std::uint32_t largest_update = 256U << 20; // Far more than a release.

struct Release {
    FileVersion version{};
    std::string page, download, sha256; // The last one in lower case.
    std::uint32_t size{};
    bool zip{}; // With the installer in it.
};
// One of the project's own release addresses, of plain characters only.
inline bool release_address(std::string_view url, std::string_view pages, std::string_view kind) {
    if (!url.starts_with(pages) || url.size() > 512 || url.find("..") != url.npos || !url.substr(pages.size()).starts_with(kind)) return false;
    return std::all_of(url.begin() + pages.size(), url.end(), [](char c) { return isalnum(static_cast<unsigned char>(c)) || std::string_view("-_./+").find(c) != std::string_view::npos; });
}
// GitHub may or may not put each value on a line of its own.
inline std::string without_spaces(std::string_view json) {
    std::string text;
    text.reserve(json.size());
    bool quoted{};
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (quoted && c == '\\' && i + 1 < json.size()) { text += c; text += json[++i]; continue; }
        if (c == '"') quoted = !quoted;
        if (quoted || !isspace(static_cast<unsigned char>(c))) text += c;
    }
    return text;
}
// Those with a file for this app that GitHub knows the SHA-256 of. Throws when this is not a list of releases.
inline std::vector<Release> releases_in(std::string_view json, bool test_versions, const Project& project = cheeky_project) {
    const auto list = without_spaces(json);
    if (!list.starts_with('[')) throw std::runtime_error("GitHub's answer is not a list of releases.");
    std::vector<Release> releases;
    for (const auto entry : json_objects(list)) {
        if (json_member(entry, "draft") != "false" || (!test_versions && json_member(entry, "prerelease") != "false")) continue;
        Release release{parse_version(json_text(json_member(entry, "tag_name"))), json_text(json_member(entry, "html_url"))};
        if (release.version == FileVersion{} || !release_address(release.page, project.pages, "tag/")) continue;
        for (const auto asset : json_objects(json_member(entry, "assets"))) {
            const auto name = json_text(json_member(asset, "name")), digest = json_text(json_member(asset, "digest")), address = json_text(json_member(asset, "browser_download_url"));
            const auto kind = project.asset(name);
            const auto size = parse_number(json_member(asset, "size"));
            if (kind == Asset::none || (kind == Asset::zip && !release.download.empty()) || !digest.starts_with("sha256:") || digest.size() != 71 || size < 1 || size > largest_update || !release_address(address, project.pages, "download/")) continue;
            release.download = address; release.sha256 = digest.substr(7); release.size = static_cast<std::uint32_t>(size); release.zip = kind == Asset::zip;
        }
        if (!release.download.empty()) releases.push_back(std::move(release));
    }
    return releases;
}
// The highest version, whatever the order of the list.
inline std::optional<Release> newest_release(std::string_view json, bool test_versions, const Project& project = cheeky_project) {
    const auto releases = releases_in(json, test_versions, project);
    const auto newest = std::max_element(releases.begin(), releases.end(), [](const Release& a, const Release& b) { return a.version < b.version; });
    return newest == releases.end() ? std::nullopt : std::optional(*newest);
}
// Asks GitHub. Sends nothing but the request itself.
inline std::string fetch_releases(const Project& project = cheeky_project) {
    const auto require = [](bool fine) { if (!fine) throw std::runtime_error("GitHub could not be reached."); };
    const Internet session(WinHttpOpen(L"cheeky-companion", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    WinHttpSetTimeouts(session.value, 5000, 5000, 5000, 10000);
    const Internet connection(WinHttpConnect(session.value, releases_host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    const Internet request(WinHttpOpenRequest(connection.value, L"GET", project.releases, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
    require(WinHttpSendRequest(request.value, L"Accept: application/vnd.github+json", static_cast<DWORD>(-1), nullptr, 0, 0, 0) && WinHttpReceiveResponse(request.value, nullptr));
    DWORD status{}, bytes = sizeof(status);
    require(WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &bytes, nullptr));
    if (status == 403 || status == 429) throw std::runtime_error("GitHub is busy. Try again in an hour.");
    if (status != HTTP_STATUS_OK) throw std::runtime_error("GitHub answered with error " + std::to_string(status) + ".");
    std::string text;
    for (;;) {
        char part[1 << 14];
        DWORD got{};
        require(WinHttpReadData(request.value, part, sizeof(part), &got));
        if (!got) return text;
        text.append(part, got);
        require(text.size() < 8U << 20);
    }
}
// Windows' own tool. Nothing from the archive is run by it.
inline void unpack_zip(const std::filesystem::path& zip, const std::filesystem::path& folder) {
    wchar_t system[MAX_PATH]{};
    GetSystemDirectoryW(system, MAX_PATH);
    const auto tar = std::filesystem::path(system) / L"tar.exe";
    auto command = L"\"" + tar.wstring() + L"\" -m -xf \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\"";
    STARTUPINFOW start{sizeof(start)};
    PROCESS_INFORMATION process{};
    DWORD result = 1;
    if (CreateProcessW(tar.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.c_str(), &start, &process)) {
        const Handle thread(process.hThread), running(process.hProcess);
        WaitForSingleObject(running.value, INFINITE);
        GetExitCodeProcess(running.value, &result);
    }
    if (result) throw std::runtime_error("Windows could not unpack the update.");
}
// Saves a checked download and returns its installer. The folder is the updater's own.
inline std::filesystem::path save_update(std::span<const BYTE> data, bool zip, const std::filesystem::path& folder) {
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    std::filesystem::create_directories(folder, error);
    const auto file = folder / (zip ? L"Cheeky.zip" : installer_filename);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    if (out.fail()) throw std::runtime_error("Could not save the update. Is the disk full?");
    if (!zip) return file;
    unpack_zip(file, folder);
    std::filesystem::path legacy;
    for (std::filesystem::recursive_directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().filename().wstring();
        if (CompareStringOrdinal(name.c_str(), -1, installer_filename, -1, TRUE) == CSTR_EQUAL) return entry->path();
        if (lower(name) == L"cheekyopenxrsetup.exe") legacy = entry->path();
    }
    if (!legacy.empty()) return legacy;
    throw std::runtime_error("This release has no installer in it.");
}
// Refuses anything with another SHA-256.
inline std::vector<BYTE> download_release(const Release& release, const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    const auto path = std::wstring(release.download.begin() + release_site.size(), release.download.end()); // Plain characters only.
    const RemoteFile file{downloads_host, path.c_str(), 0, release.size, release.size, release.sha256.c_str()};
    auto data = unpack(file, fetch(file, cancel, progress));
    if (cancel) throw DownloadCancelled{};
    return data;
}
// The newest OpenComposite, and where it is kept for the next game. All its releases are marked as test versions.
inline std::optional<Release> find_opencomposite() {
    const auto json = fetch_releases(opencomposite_project);
    Builds builds;
    for (const auto& release : releases_in(json, true, opencomposite_project)) builds.push_back({release.version, release.sha256});
    remember_builds(builds);
    return newest_release(json, true, opencomposite_project);
}
inline std::filesystem::path get_opencomposite() {
    const auto release = find_opencomposite();
    if (!release) throw std::runtime_error("GitHub has no OpenComposite for 64-bit games.");
    if (shared_directory().empty()) throw std::runtime_error("Windows did not say where programs keep their data.");
    const auto target = shared_directory().parent_path() / L"OpenComposite" / openvr_file;
    if (sha256(read_file(target)) != release->sha256) save_shared(target, download_release(*release, {}, {}));
    if (!is_opencomposite(read_file(target))) throw std::runtime_error("The download is not OpenComposite.");
    return target;
}
inline std::filesystem::path download_update(const Release& release, const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    const auto data = download_release(release, cancel, progress);
    std::error_code error;
    const auto temporary = std::filesystem::temp_directory_path(error);
    if (error) throw std::runtime_error("Windows has no folder for temporary files.");
    return save_update(data, release.zip, temporary / L"CheekyUpdate");
}
// Windows asks for permission. The installer starts the new companion when it is
// done, and asks rather than closing a game that still uses Cheeky.
inline DWORD start_installer(const std::filesystem::path& installer, HWND window) {
    SHELLEXECUTEINFOW run{sizeof(run)};
    run.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI; run.hwnd = window; run.lpFile = installer.c_str();
    run.lpParameters = L"/SILENT /NOCLOSEAPPLICATIONS /NORESTART"; run.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&run) ? ERROR_SUCCESS : GetLastError();
}
}
