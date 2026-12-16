#pragma once
// The companion's game list, and NVIDIA's DLSS 5 file in the install folder.
#include "client.hpp"
#include <Softpub.h>
#include <wintrust.h>
#include <wincrypt.h>
#pragma comment(lib, "version.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace cheeky::companion {
struct Game {
    std::wstring executable; // Lowercase file name, which identifies it.
    std::wstring name;
    bool enabled{};
    DWORD pid{}; // 0: not running with Cheeky.
    std::filesystem::path path; // Empty when never seen.
    std::filesystem::path uevr; // UEVR's folder for it, when UEVR starts Cheeky there.
};

inline std::wstring version_text(const std::filesystem::path& file, const wchar_t* field) {
    DWORD ignored{};
    const auto size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
    std::vector<BYTE> data(size);
    struct { WORD language, codepage; }* translation{};
    UINT length{};
    if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &length) || length < sizeof(*translation)) return {};
    wchar_t query[128]{};
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", translation->language, translation->codepage, field);
    wchar_t* text{};
    if (!VerQueryValueW(data.data(), query, reinterpret_cast<void**>(&text), &length) || !length) return {};
    std::wstring result(text, wcsnlen(text, length));
    result.erase(0, result.find_first_not_of(L' '));
    result.erase(result.find_last_not_of(L' ') + 1);
    return result;
}
// "AssettoCorsaRally-Win64-Shipping" -> "Assetto Corsa Rally"
inline std::wstring readable_name(std::wstring stem) {
    if (const auto tail = lower(stem).find(L"-win64-shipping"); tail != stem.npos) stem.resize(tail);
    std::wstring out;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const bool separator = stem[i] == L'_' || stem[i] == L' ';
        const bool year = i && iswdigit(stem[i]) && !iswdigit(stem[i - 1]) && stem.size() - i >= 4 && iswdigit(stem[i + 3]);
        if ((separator || year || (i && iswupper(stem[i]) && iswlower(stem[i - 1]))) && !out.empty() && out.back() != L' ') out += L' ';
        if (!separator) out += stem[i];
    }
    return out;
}
// What the game list shows large: "Zero Caliber 2" -> "ZC2", "dirtrally2" -> "DIRT2", "LMUltimate" -> "LMU".
inline std::wstring short_code(const std::wstring& name) {
    std::vector<std::wstring> words(1);
    for (const auto c : name) {
        if (iswalnum(c)) words.back() += c;
        else if (!words.back().empty() && c != L'\'' && c != L'\x2019') words.emplace_back();
    }
    if (words.back().empty()) words.pop_back();
    if (words.empty()) return L"?";
    std::wstring code;
    if (words.size() == 1) {
        const auto& word = words.front();
        std::size_t capitals{}, digits = word.size();
        while (capitals < word.size() && iswupper(word[capitals])) ++capitals;
        while (digits && iswdigit(word[digits - 1])) --digits;
        code = word.substr(0, std::min<std::size_t>(capitals > 1 ? capitals : 4, digits ? digits : 4));
        if (digits) code += word.substr(digits).substr(0, 2);
    } else for (const auto& word : words) // A year keeps its last two digits.
        code += iswdigit(word.front()) ? word.substr(word.size() > 2 ? word.size() - 2 : 0) : word.substr(0, 1);
    code.resize(std::min<std::size_t>(code.size(), 5));
    for (auto& c : code) c = static_cast<wchar_t>(towupper(c));
    return code;
}
// <library>\steamapps\common\<folder>, when the file is in one.
inline std::filesystem::path steam_folder(const std::filesystem::path& executable) {
    auto folder = executable.parent_path();
    while (folder.has_relative_path() && lower(folder.parent_path().filename().wstring()) != L"common") folder = folder.parent_path();
    return lower(folder.parent_path().parent_path().filename().wstring()) == L"steamapps" ? folder : std::filesystem::path{};
}
// An attribute in the MicrosoftGame.Config that comes with each Xbox app game. Empty when there is none.
inline std::wstring xbox_config(const std::filesystem::path& folder, std::string_view element, std::string_view attribute) {
    std::ifstream file(folder / L"MicrosoftGame.Config", std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    const auto start = text.find("<" + std::string(element) + " ");
    if (start == text.npos) return {};
    const auto tag = text.substr(start, text.find('>', start) - start), name = " " + std::string(attribute) + "=\"";
    const auto at = tag.find(name);
    const auto end = at == tag.npos ? at : tag.find('"', at + name.size());
    if (end == tag.npos) return {};
    const auto value = tag.substr(at + name.size(), end - at - name.size());
    return std::filesystem::path(std::u8string(value.begin(), value.end())).wstring();
}
inline std::wstring display_name(const std::wstring& executable) {
    const auto path = known_path(executable);
    // Windows does not let other programs read these, so their own name is not available.
    if (!path.empty())
        if (const auto name = xbox_config(path.parent_path(), "ShellVisuals", "DefaultDisplayName"); !name.empty() && !lower(name).starts_with(L"ms-resource:") && name.find(L'&') == name.npos) return name;
    if (!path.empty())
        for (const auto* field : {L"ProductName", L"FileDescription"})
            // Engines often leave a placeholder here.
            if (const auto name = version_text(path, field); name.size() > 2 && name.size() < 48 && lower(name) != L"unreal engine" &&
                lower(name) != L"bootstrappackagedgame" && !lower(name).ends_with(L".exe")) {
                // "ZeroCaliber_2" is the project's name; Steam's folder often has the game's.
                const auto folder = steam_folder(path).filename().wstring();
                return name.find(L' ') == name.npos && folder.find(L' ') != folder.npos ? folder : name;
            }
    return readable_name((path.empty() ? std::filesystem::path(executable) : path).stem().wstring());
}
// Those UEVR last started Cheeky in.
inline std::vector<std::wstring> uevr_games() {
    std::vector<std::wstring> games;
    Key key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, uevr_key, 0, KEY_READ, &key.value) != ERROR_SUCCESS) return games;
    std::vector<wchar_t> name(16384);
    for (DWORD i = 0;; ++i) {
        auto length = static_cast<DWORD>(name.size());
        const auto result = RegEnumValueW(key.value, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (result == ERROR_NO_MORE_ITEMS) return games;
        if (result != ERROR_SUCCESS && result != ERROR_MORE_DATA) return games;
        if (const std::wstring game(name.data(), length); valid_executable_name(game) && !uevr_profile(game).empty()) games.push_back(game);
    }
}
// Enabled and running games, and any with saved settings. `kept` adds those
// listed earlier in this session, so turning a game off does not remove it.
inline std::vector<Game> list_games(const std::vector<std::wstring>& kept) {
    std::vector<Game> games;
    const auto add = [&](const std::wstring& executable) -> Game& {
        const auto name = lower(executable);
        for (auto& game : games) if (game.executable == name) return game;
        const auto profile = uevr_profile(name);
        return games.emplace_back(Game{name, display_name(executable), profile.empty() ? opted_in(name) : uevr_enabled(profile), 0, known_path(name), profile});
    };
    for (const auto& running : running_games()) {
        remember_path(running.executable);
        add(running.executable.filename().wstring()).pid = running.pid;
    }
    std::error_code error;
    const auto root = config_directory(L"any.exe").parent_path();
    if (!root.empty())
        for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error))
            if (std::error_code ignored; std::filesystem::exists(entry->path() / L"CheekyFoveatedDLSS.ini", ignored))
                add(entry->path().filename().wstring() + L".exe");
    for (const auto& name : enabled_games()) add(name);
    for (const auto& name : uevr_games()) add(name);
    for (const auto& name : kept) add(name);
    std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) {
        return (a.pid != 0) != (b.pid != 0) ? a.pid != 0 : CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return games;
}

// ---- nvngx_dlssnr.dll ----
inline constexpr wchar_t nr_file[] = L"nvngx_dlssnr.dll";
// The folder of the layer that games load, which is where its host looks.
inline std::filesystem::path layer_directory() {
    Key key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_64KEY, &key.value) != ERROR_SUCCESS) return {};
    for (DWORD i = 0;; ++i) {
        wchar_t name[4096]{};
        DWORD length = 4096, value{}, bytes = sizeof(value), type{};
        const auto result = RegEnumValueW(key.value, i, name, &length, nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes);
        if (result == ERROR_NO_MORE_ITEMS) return {};
        const std::filesystem::path manifest(name);
        if (result == ERROR_SUCCESS && type == REG_DWORD && value == 0 && lower(manifest.filename().wstring()) == L"xr_apilayer_cheeky_foveated_dlss.json")
            return manifest.parent_path();
    }
}
// The file a game loads, in the order load_nr_runtime_module searches: beside
// the host, beside the game's program, beside the layer. Any may be empty.
inline std::filesystem::path find_nr(const std::filesystem::path& layer, const std::filesystem::path& program, const std::filesystem::path& plugin = {}) {
    std::error_code error;
    const auto host = layer.empty() ? layer : layer / L"Host";
    for (const auto& directory : plugin.empty() ? std::vector{host, program.parent_path(), layer} : std::vector{plugin, program.parent_path(), layer, host})
        if (!directory.empty() && std::filesystem::is_regular_file(directory / nr_file, error)) return directory / nr_file;
    return {};
}
inline bool is_64_bit_dll(const std::filesystem::path& file) {
    const Handle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    DWORD bytes{};
    return handle && ReadFile(handle.value, &dos, sizeof(dos), &bytes, nullptr) && bytes == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        SetFilePointerEx(handle.value, {.QuadPart = dos.e_lfanew}, nullptr, FILE_BEGIN) && ReadFile(handle.value, &nt, sizeof(nt), &bytes, nullptr) &&
        bytes == sizeof(nt) && nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 && (nt.FileHeader.Characteristics & IMAGE_FILE_DLL);
}
// A valid Windows signature whose signer is NVIDIA.
inline bool signed_by_nvidia(const std::filesystem::path& file) {
    WINTRUST_FILE_INFO info{sizeof(info)};
    info.pcwszFilePath = file.c_str();
    WINTRUST_DATA data{sizeof(data)};
    data.dwUIChoice = WTD_UI_NONE; data.fdwRevocationChecks = WTD_REVOKE_NONE; data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info; data.dwStateAction = WTD_STATEACTION_VERIFY; data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const auto none = static_cast<HWND>(INVALID_HANDLE_VALUE);
    bool nvidia{};
    if (WinVerifyTrust(none, &action, &data) == ERROR_SUCCESS)
        if (auto* const provider = WTHelperProvDataFromStateData(data.hWVTStateData))
            if (auto* const signer = WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0))
                if (auto* const certificate = WTHelperGetProvCertFromChain(signer, 0)) {
                    wchar_t name[256]{};
                    CertGetNameStringW(certificate->pCert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_ORGANIZATION_NAME), name, 256);
                    nvidia = lower(name).starts_with(L"nvidia");
                }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(none, &action, &data);
    return nvidia;
}
// Copies beside the layer. An existing different file is kept as .bak.
inline DWORD install_nr(const std::filesystem::path& source, const std::filesystem::path& directory) {
    std::error_code error;
    const auto target = directory / nr_file, temporary = directory / L"nvngx_dlssnr.dll.new", backup = directory / L"nvngx_dlssnr.dll.bak";
    if (directory.empty() || !std::filesystem::is_directory(directory, error)) return ERROR_PATH_NOT_FOUND;
    if (std::filesystem::equivalent(source, target, error)) return ERROR_SUCCESS;
    if (!is_64_bit_dll(source)) return ERROR_BAD_EXE_FORMAT;
    if (!CopyFileW(source.c_str(), temporary.c_str(), FALSE)) return GetLastError();
    const bool replaced = std::filesystem::exists(target, error)
        ? ReplaceFileW(target.c_str(), temporary.c_str(), backup.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE
        : MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
    const auto result = replaced ? ERROR_SUCCESS : GetLastError();
    if (!replaced) DeleteFileW(temporary.c_str());
    return result;
}
}
