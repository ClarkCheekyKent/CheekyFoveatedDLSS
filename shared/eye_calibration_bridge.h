#pragma once
#include <cstdint>

// Process-local, versioned bridge. No OpenXR or STL types cross the DLL boundary.
// The layer retains the provider module before caching these callbacks.
struct CheekyEyeCalibrationBridgeV1 {
    std::uint32_t size{sizeof(CheekyEyeCalibrationBridgeV1)};
    std::uint32_t version{1};
    bool(__cdecl* begin)(std::uint64_t session_generation, std::uint32_t graphics_api) noexcept {};
    std::uint64_t(__cdecl* capture)(std::uint64_t session_generation, void* texture, void* queue,
                                    std::uint32_t graphics_api, std::uint32_t eye, std::uint32_t array_slice,
                                    float u0, float v0, float u1, float v1) noexcept {};
    void(__cdecl* result)(std::uint64_t ticket, int result, std::uint32_t eye) noexcept {};
    void(__cdecl* destroy)(std::uint64_t session_generation) noexcept {};
};
using CheekyGetEyeCalibrationBridgeFn = bool(__cdecl*)(CheekyEyeCalibrationBridgeV1*) noexcept;
// Optional export, independent of the existing capture ABI. Older layers/cores
// still interoperate, but do not suppress misses based on motion.
using CheekyCalibrationObservePoseFn = void(__cdecl*)(std::uint64_t session, std::uint64_t space,
    std::int64_t display_time, const float* xyzw, bool valid) noexcept;
// Optional export for shadow eye identity: the host released an image that
// carried these eyes (bit 0 left, bit 1 right) in the last submitted frame.
// qpc is QueryPerformanceCounter at the release call.
using CheekyEyeIdentityObserveReleaseFn = void(__cdecl*)(std::uint64_t session, std::uint32_t eye_mask,
    std::uint64_t qpc) noexcept;
// Optional export for shadow eye identity: a D3D12 eye image (ID3D12Resource)
// about to be released, its queue (ID3D12CommandQueue), its D3D12 resource
// state and the eye's normalised rectangle. Ignored unless the GPU signals are on.
using CheekyEyeIdentitySubmitImage12Fn = void(__cdecl*)(void* image, void* queue, std::uint32_t state,
    std::uint32_t eye, std::uint32_t slice, float u0, float v0, float u1, float v1) noexcept;
