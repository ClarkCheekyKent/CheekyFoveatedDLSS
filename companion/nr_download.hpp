#pragma once
// Gets NVIDIA's DLSS 5 file. Cheeky does not include it: the app takes it out
// of NVIDIA's own package when the user asks, and keeps one copy for all games.
#include "games.hpp"
#include "lzma2.hpp"
#include <atomic>
#include <bcrypt.h>
#include <functional>
#include <winhttp.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace cheeky::companion {
// A file inside the package: each is packed on its own, so only its bytes are fetched.
struct PackedFile {
    std::uint64_t offset;
    std::uint32_t packed, size;
    const char* sha256; // Of the unpacked file. Nothing else is ever kept.
};
// For a newer package, change all of this together.
namespace nr_package {
inline constexpr wchar_t host[] = L"d1oqksizpb0e3d.cloudfront.net", path[] = L"/rtx-remix-ngx_sdk_dlnr@2.7z";
inline constexpr FileVersion version{310, 9, 16, 0};
inline constexpr PackedFile library{183888123, 183962489, 266424944, "2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f"};
inline constexpr PackedFile license{32, 8597, 26727, "3027f23ca5a46dd9cb8183fbd522983a86f64d7daac5982912bf9f214671f294"};
}
inline constexpr wchar_t nr_license_file[] = L"nvngx_dlssnr LICENSE.txt";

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
inline std::vector<BYTE> fetch(const PackedFile& file, const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    const auto require = [](bool fine) { if (!fine) throw std::runtime_error("The download was interrupted. Check your internet connection and try again."); };
    const Internet session(WinHttpOpen(L"CheekyCompanion", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    WinHttpSetTimeouts(session.value, 10000, 10000, 30000, 30000);
    const Internet connection(WinHttpConnect(session.value, nr_package::host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    const Internet request(WinHttpOpenRequest(connection.value, L"GET", nr_package::path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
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
inline std::vector<BYTE> unpack(const PackedFile& file, std::span<const BYTE> packed) {
    std::vector<BYTE> data(file.size);
    Lzma2::unpack(packed, data);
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
inline std::filesystem::path get_nr_license() {
    const auto target = shared_nr_directory() / nr_license_file;
    std::error_code error;
    if (!std::filesystem::exists(target, error)) save_shared(target, unpack(nr_package::license, fetch(nr_package::license, {}, {})));
    return target;
}
inline void download_nr(const std::atomic<bool>& cancel, const std::function<void(std::uint32_t)>& progress) {
    if (shared_nr_directory().empty()) throw std::runtime_error("Windows did not say where programs keep their data.");
    get_nr_license();
    const auto library = unpack(nr_package::library, fetch(nr_package::library, cancel, progress));
    if (cancel) throw DownloadCancelled{};
    save_shared(shared_nr_directory() / nr_file, library);
}
}
