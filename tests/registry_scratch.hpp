#pragma once
// This process sees an empty registry root until the end of the scope, so a
// test neither depends on the user's own switches nor changes them.
#include <Windows.h>
#include <stdexcept>
#include <string>

class RegistryScratch {
public:
    explicit RegistryScratch(HKEY root) : root_(root), path_(L"Software\\CheekyFoveatedDLSS\\Test-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) +
        (root == HKEY_LOCAL_MACHINE ? L"-machine" : L"-user")) {
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path_.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key_, nullptr) != ERROR_SUCCESS ||
            RegOverridePredefKey(root_, key_) != ERROR_SUCCESS) throw std::runtime_error("Scratch registry");
    }
    RegistryScratch(const RegistryScratch&) = delete;
    RegistryScratch& operator=(const RegistryScratch&) = delete;
    ~RegistryScratch() { RegOverridePredefKey(root_, nullptr); RegCloseKey(key_); RegDeleteTreeW(HKEY_CURRENT_USER, path_.c_str()); }

private:
    HKEY root_, key_{};
    std::wstring path_;
};
