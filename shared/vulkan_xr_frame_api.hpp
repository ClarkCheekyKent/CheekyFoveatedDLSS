#pragma once

#include "vulkan_overlay_api.hpp"
#include <cstdint>

struct CheekyVulkanXrSource {
    std::uint64_t chain{};
    VkImage image{};
    VkFormat format{};
    VkExtent2D extent{};
    std::uint32_t layers{};
};

struct CheekyVulkanXrEye {
    std::uint64_t chain{};
    std::uint32_t layer{};
    VkRect2D rect{};
    float fixed_u{.5F}, fixed_v{.5F};
    float gaze_u{.5F}, gaze_v{.5F};
    bool gaze_valid{};
};

struct CheekyVulkanXrOutput {
    VkImage image{};
    VkFormat format{};
    VkExtent2D extent{};
};

struct CheekyVulkanXrResult {
    unsigned generated{};
    bool neural{}, shared_flow{};
};

// Commands use the application's Vulkan device. Handles and allocations stay
// in the runtime DLL. All calls for a session are serialized by the XR layer.
struct CheekyVulkanXrFramesV1 {
    std::uint32_t size{sizeof(CheekyVulkanXrFramesV1)};
    void* (*create)(const CheekyVulkanMenuBinding*) noexcept{};
    void (*destroy)(void*) noexcept{};
    bool (*supports)(void*, VkFormat) noexcept{};
    bool (*capture)(void*, const CheekyVulkanXrSource*, std::uint64_t frame) noexcept{};
    void (*forget)(void*, std::uint64_t chain) noexcept{};
    CheekyVulkanXrResult (*prepare)(void*, const CheekyVulkanXrEye* eyes, std::uint64_t frame,
        unsigned generated_phases, bool neural) noexcept{};
    bool (*upload)(void*, const CheekyVulkanXrOutput* eyes, unsigned phase) noexcept{};
    void (*reset)(void*) noexcept{};
    void (*lock_queue)(void*) noexcept{};
    void (*unlock_queue)(void*) noexcept{};
    void (*tick)(void*,bool running) noexcept{};
};

using CheekyVulkanXrGetFramesV1 = bool (*)(CheekyVulkanXrFramesV1*) noexcept;
