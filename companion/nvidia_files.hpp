#pragma once
// Gets NVIDIA's files for DLSS 5 and for Cheeky's frame generation. Cheeky does
// not include them: the app fetches them from NVIDIA when the user asks, and
// keeps one copy for all games.
#include "games.hpp"
#include "lzma2.hpp"
#include <atomic>
#include <bcrypt.h>
#include <functional>
#include <winhttp.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace cheeky::companion {
// A file on a server, or inside an archive there: each is packed on its own, so
// only its bytes are fetched. Not packed when both sizes are the same.
struct RemoteFile {
    const wchar_t *host, *path;
    std::uint64_t offset;
    std::uint32_t packed, size;
    const char* sha256; // Of the unpacked file. Nothing else is ever kept.
};
struct NvidiaFile {
    const wchar_t *name, *license_name; // In the shared folder.
    FileVersion version;
    RemoteFile library, license;
};
enum NvidiaFileId { dlss5_file, frame_gen_file, nvidia_file_count };
inline constexpr wchar_t remix_host[] = L"d1oqksizpb0e3d.cloudfront.net", remix_package[] = L"/rtx-remix-ngx_sdk_dlnr@2.7z", github[] = L"raw.githubusercontent.com";
// For a newer version, change all of one entry together.
inline constexpr NvidiaFile nvidia_files[nvidia_file_count]{
    {nr_file, L"nvngx_dlssnr LICENSE.txt", {310, 9, 16, 0},
        {remix_host, remix_package, 183888123, 183962489, 266424944, "2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f"},
        {remix_host, remix_package, 32, 8597, 26727, "3027f23ca5a46dd9cb8183fbd522983a86f64d7daac5982912bf9f214671f294"}},
    {fg_file, L"nvngx_dlssg LICENSE.txt", {310, 9, 16, 0},
        {github, L"/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlssg.dll", 0, 7506544, 7506544, "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"},
        {github, L"/NVIDIA/DLSS/v310.9.16/LICENSE.txt", 0, 26620, 26620, "d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0"}}};

struct DownloadCancelled {};
struct Internet {
    HINTERNET value{};
    Internet(HINTERNET h) : value(h) { if (!value) throw std::runtime_error("Could not reach the download server. Check your internet connection."); }
    Internet(const Internet&) = delete;
    Internet& operator=(const Internet&) = delete;
    ~Internet() { WinHttpCloseHandle(value); }
};
inline std::string sha256(std::span<const BYTE> data) {
    BYTE hash[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<BYTE*>(data.data()), static_cast<ULONG>(data.size()), hash, sizeof(hash)) < 0) return {};
    std::string text;
    for (const auto b : hash) { char part[3]{}; sprintf_s(part, "%02x", b); text += part; }
    return text;
}
inline std::vector<BYTE> fetch(const RemoteFile& file, const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    const auto require = [](bool fine) { if (!fine) throw std::runtime_error("The download was interrupted. Check your internet connection and try again."); };
    const Internet session(WinHttpOpen(L"CheekyCompanion", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    WinHttpSetTimeouts(session.value, 10000, 10000, 30000, 30000);
    const Internet connection(WinHttpConnect(session.value, file.host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    const Internet request(WinHttpOpenRequest(connection.value, L"GET", file.path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
    const auto range = L"Range: bytes=" + std::to_wstring(file.offset) + L"-" + std::to_wstring(file.offset + file.packed - 1);
    require(WinHttpSendRequest(request.value, range.c_str(), static_cast<DWORD>(-1), nullptr, 0, 0, 0) && WinHttpReceiveResponse(request.value, nullptr));
    DWORD status{}, bytes = sizeof(status);
    require(WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &bytes, nullptr));
    if (status != HTTP_STATUS_PARTIAL_CONTENT) throw std::runtime_error("The server does not offer this file any more (answer " + std::to_string(status) + "). Look for a newer Cheeky.");
    std::vector<BYTE> data(file.packed);
    for (std::uint32_t done = 0; done < file.packed;) {
        if (cancel) throw DownloadCancelled{};
        DWORD got{};
        require(WinHttpReadData(request.value, data.data() + done, std::min<DWORD>(file.packed - done, 1 << 18), &got) && got);
        done += got;
        if (progress) progress(done);
    }
    return data;
}
inline std::vector<BYTE> unpack(const RemoteFile& file, std::span<const BYTE> packed) {
    std::vector<BYTE> data(file.size);
    if (file.packed != file.size) Lzma2::unpack(packed, data);
    else if (packed.size() == data.size()) std::copy(packed.begin(), packed.end(), data.begin());
    if (sha256(data) != file.sha256) throw std::runtime_error("The download is not the expected file, so it was not kept.");
    return data;
}
// A game keeps using a replaced file until it closes; what is left of it goes the next time.
inline void save_shared(const std::filesystem::path& target, std::span<const BYTE> data) {
    const std::filesystem::path temporary = target.wstring() + L".new", old = target.wstring() + L".old";
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    file.close();
    if (file.fail()) { std::filesystem::remove(temporary, error); throw std::runtime_error("Could not save the file. Is the disk full?"); }
    DeleteFileW(old.c_str());
    const bool had = std::filesystem::exists(target, error);
    if (had && !MoveFileExW(target.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(temporary, error);
        throw std::runtime_error("The old file is in use. Close your VR games and try again.");
    }
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        if (had) MoveFileExW(old.c_str(), target.c_str(), 0);
        std::filesystem::remove(temporary, error);
        throw std::runtime_error("Could not save the file in Cheeky's folder.");
    }
    DeleteFileW(old.c_str());
}
inline std::filesystem::path get_license(const NvidiaFile& file) {
    const auto target = shared_directory() / file.license_name;
    std::error_code error;
    if (!std::filesystem::exists(target, error)) save_shared(target, unpack(file.license, fetch(file.license, {}, {})));
    return target;
}
inline void download(const NvidiaFile& file, const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    if (shared_directory().empty()) throw std::runtime_error("Windows did not say where programs keep their data.");
    get_license(file);
    const auto library = unpack(file.library, fetch(file.library, cancel, progress));
    if (cancel) throw DownloadCancelled{};
    save_shared(shared_directory() / file.name, library);
}
}
