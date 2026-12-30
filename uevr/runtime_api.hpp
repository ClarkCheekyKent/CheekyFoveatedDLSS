#pragma once
#include <Windows.h>
#include <cstdint>
#include <cstddef>
#include "runtime_host_api.hpp"

// Legacy UEVR adapter boundary, retained byte-for-byte for existing adapters.
// New hosts use runtime_host_api.hpp and the CheekyRuntime_* exports.
constexpr std::uint32_t cheeky_uevr_abi = 1;
constexpr std::size_t cheeky_uevr_message_capacity = cheeky_runtime_message_capacity;
struct CheekyUEVRStart {
    std::uint32_t size{sizeof(CheekyUEVRStart)};
    std::uint32_t abi{cheeky_uevr_abi};
    const wchar_t* config_directory{};
    std::uint32_t renderer{}; // UEVR: 0 DX11, 1 DX12
    void* device{};
    void* queue{};
    std::uint64_t* attachment{};
};
using CheekyUEVRStartFn = bool (*)(const CheekyUEVRStart*);
using CheekyUEVRDetachFn = void (*)(std::uint64_t);
using CheekyUEVRTickFn = void (*)(std::uint64_t, std::uint32_t, void*, void*);
using CheekyUEVRAttachOpenVRFn = bool (*)(std::uint64_t, void*);
struct CheekyUEVRStereoProjection {
    std::uint32_t size{sizeof(CheekyUEVRStereoProjection)}, abi{1};
    std::uint32_t active{}, output_width{}, output_height{};
    float matrices[2][16]{};
};
using CheekyUEVRPublishStereoFn = bool (*)(std::uint64_t, const CheekyUEVRStereoProjection*);
using CheekyUEVRPublishRenderingModeFn = bool (*)(std::uint64_t, std::uint32_t);
using CheekyUEVRCommandFn = bool (*)(std::uint64_t, const char*);
using CheekyUEVRSnapshotFn = bool (*)(char*, std::uint32_t);
// Every export contains exceptions. Detach is a loader-lock-safe atomic store.
