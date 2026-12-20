#pragma once
#include "vulkan_api.hpp"
#include <array>
#include <memory>
#include <mutex>

namespace cheeky::foveated_dlss {
bool vulkan_observe_device(VkInstance,VkPhysicalDevice,VkDevice,PFN_vkGetInstanceProcAddr,PFN_vkGetDeviceProcAddr);
void vulkan_runtime_frame(VkDevice, VkQueue = VK_NULL_HANDLE) noexcept;
void vulkan_runtime_xr_frame(VkDevice,VkQueue) noexcept;
std::shared_ptr<VulkanDeviceApi> vulkan_command_device(VkCommandBuffer) noexcept;
std::shared_ptr<VulkanDeviceApi> vulkan_observed_device(VkDevice) noexcept;
std::shared_ptr<std::recursive_mutex> vulkan_queue_gate(VkQueue, VkDevice) noexcept;
VkResult vulkan_allocate_private_commands(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*) noexcept;
bool vulkan_image_layout(VkCommandBuffer, const VulkanImageInfo&, VkImageLayout&) noexcept;
enum class VulkanGpuPass { game_sr, foveated_sr, nr_before, nr_after, count };
struct VulkanTimingWorkload {
    unsigned input_width{},input_height{},output_width{},output_height{},quality{},flags{},feature_id{};
    bool operator==(const VulkanTimingWorkload&) const = default;
};
struct VulkanGpuSample {
    double ms{},focus_ms{},periphery_ms{};
    VulkanTimingWorkload workload;
};
using VulkanGpuTimings = std::array<VulkanGpuSample,static_cast<std::size_t>(VulkanGpuPass::count)>;
struct VulkanGpuTimer {
    explicit VulkanGpuTimer(VkCommandBuffer) noexcept;
    // End of focus work, then end of optional periphery work in a foveated SR call.
    void checkpoint() noexcept;
    void finish(VulkanGpuPass,VulkanTimingWorkload) noexcept;
private:
    VkCommandBuffer command;
    unsigned index{UINT32_MAX}, query_count{1};
};
VulkanGpuTimings vulkan_gpu_timings() noexcept;
void vulkan_forget_command(VkCommandBuffer) noexcept;
void vulkan_release_device(VkDevice) noexcept;
void vulkan_install_ngx_hooks(HMODULE) noexcept;
void vulkan_backend_forget_command(VkCommandBuffer) noexcept;
void vulkan_backend_release_device(VkDevice) noexcept;
}
