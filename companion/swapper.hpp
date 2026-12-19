#pragma once
// Finds DLSS Swapper, a separate free tool that replaces a game's DLSS files.
#include "games.hpp"
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace cheeky::companion {
inline constexpr wchar_t swapper_page[] = L"https://github.com/beeradmoore/dlss-swapper", swapper_name[] = L"DLSS Swapper",
    swapper_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DLSS Swapper";
// Where its installer put it.
inline std::wstring installed_swapper(HKEY root, const wchar_t* key = swapper_key) {
    const std::filesystem::path folder(registry_text(root, key, L"InstallLocation"));
    std::error_code error;
    const auto program = folder / L"DLSS Swapper.exe";
    return folder.is_absolute() && std::filesystem::is_regular_file(program, error) ? program.wstring() : std::wstring{};
}
// Everything in the Start menu, with apps from the Microsoft Store. Needs COM.
inline std::vector<std::pair<std::wstring, std::wstring>> start_menu_apps() {
    using Microsoft::WRL::ComPtr;
    ComPtr<IShellItem> folder;
    ComPtr<IEnumShellItems> items;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder))) || FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) return {};
    const auto text = [](IShellItem* item, SIGDN kind) {
        wchar_t* value{};
        if (FAILED(item->GetDisplayName(kind, &value))) return std::wstring{};
        std::wstring copy(value);
        CoTaskMemFree(value);
        return copy;
    };
    std::vector<std::pair<std::wstring, std::wstring>> apps;
    for (ComPtr<IShellItem> item; items->Next(1, item.ReleaseAndGetAddressOf(), nullptr) == S_OK;)
        if (auto id = text(item.Get(), SIGDN_PARENTRELATIVEPARSING); !id.empty())
            apps.emplace_back(std::move(id), text(item.Get(), SIGDN_NORMALDISPLAY));
    return apps;
}
inline std::wstring start_menu_app(const wchar_t* name) {
    for (const auto& [id, title] : start_menu_apps()) if (lower(title) == lower(name)) return L"shell:AppsFolder\\" + id;
    return {};
}
// What opens it, or nothing. A copy that was only unpacked somewhere is not found.
inline std::wstring find_swapper() {
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE})
        if (auto program = installed_swapper(root); !program.empty()) return program;
    return start_menu_app(swapper_name);
}
}
