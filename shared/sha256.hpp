#pragma once
#include <Windows.h>
#include <bcrypt.h>
#include <cstdio>
#include <span>
#include <string>
#pragma comment(lib, "bcrypt.lib")

namespace cheeky::companion {
inline std::string sha256(std::span<const BYTE> data) {
    BYTE hash[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<BYTE*>(data.data()), static_cast<ULONG>(data.size()), hash, sizeof(hash)) < 0) return {};
    std::string text;
    for (const auto b : hash) { char part[3]{}; sprintf_s(part, "%02x", b); text += part; }
    return text;
}
}
