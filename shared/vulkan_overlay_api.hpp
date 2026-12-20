#pragma once
#include <Windows.h>
#include <cstdint>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "../third_party/vulkan/include/vulkan/vulkan_core.h"

// Resident host boundary. All pointed-to data is borrowed for this call only.
struct CheekyVulkanPresent {
    unsigned size{sizeof(CheekyVulkanPresent)};
    VkInstance instance{};VkPhysicalDevice physical{};VkDevice device{};
    VkQueue queue{};unsigned queue_family{};
    PFN_vkGetInstanceProcAddr gipa{};PFN_vkGetDeviceProcAddr gdpa{};
    HWND window{};VkSwapchainKHR swapchain{};VkFormat format{};VkColorSpaceKHR color_space{};
    VkExtent2D extent{};unsigned image_count{};const VkImage* images{};
    unsigned present_index{};
    const VkPresentInfoKHR* present{};PFN_vkQueuePresentKHR next{};
};
using CheekyVulkanPresentFn=VkResult(*)(const CheekyVulkanPresent*);
using CheekyVulkanDestroyFn=void(*)(VkDevice,VkSwapchainKHR);

// The OpenXR layer owns the swapchains. The host renders into an acquired
// image on the exact queue the game bound to the session.
struct CheekyVulkanMenuBinding {
    const void* session{};
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    std::uint32_t queue_family{}, queue_index{};
    HWND window{};
};
using CheekyVulkanMenuPoll = long (__cdecl*)(const CheekyVulkanMenuBinding*, VkExtent2D*);
using CheekyVulkanMenuRender = long (__cdecl*)(const void*, VkImage, VkFormat, VkExtent2D);
using CheekyVulkanMenuRetire = void (__cdecl*)(const void*, VkImage);
