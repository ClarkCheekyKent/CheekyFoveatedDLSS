#pragma once
#include "overlay.hpp"
#include "../shared/vulkan_overlay_api.hpp"
namespace cheeky::standalone {
VkResult overlay_vulkan_present(const CheekyVulkanPresent&,const OverlayRuntime&) noexcept;
void overlay_vulkan_destroy(VkDevice,VkSwapchainKHR) noexcept;
long overlay_vulkan_menu_poll(const CheekyVulkanMenuBinding&, VkExtent2D&) noexcept;
long overlay_vulkan_menu_render(const void*, VkImage, VkFormat, VkExtent2D, const OverlayRuntime&) noexcept;
void overlay_vulkan_menu_retire(const void*, VkImage) noexcept;
}
