#pragma once
#include "vulkan_api.hpp"
#include "frame_contract.hpp"
#include "settings.hpp"
namespace cheeky::foveated_dlss {
struct VulkanBackendStatus {
    std::uint64_t calls{}, active{}, passthrough{}, failed{}, allocations{};
    unsigned input_width{},input_height{},output_width{},output_height{};
    unsigned last_result{},reconstruction_feature{};
    std::uint64_t peripheral_active{},nr_active{};
    unsigned peripheral_result{},nr_result{};
    NrProcessingOrder nr_order{NrProcessingOrder::after_upscaling};
    bool nr_running{};
    const char* reason{"Waiting for Vulkan DLSS"};
    const char* last_bypass_reason{""};
};
VulkanBackendStatus vulkan_backend_status() noexcept;
bool evaluate_vulkan_backend(VkCommandBuffer,const NgxParameters*,const DlssFrameContract&,
    const Settings&,const VulkanNgxCallbacks&,NgxResult&,const NgxHandle* game_handle=nullptr,
    NgxProgressCallback=nullptr,const VulkanNgxCallbacks* nr_callbacks=nullptr) noexcept;
NgxResult evaluate_vulkan_game_sr(VkCommandBuffer,const NgxHandle*,const NgxParameters*,
    NgxProgressCallback,const VulkanNgxCallbacks&,const DlssFrameContract&,bool measure_baseline);
void vulkan_release_view(DlssViewId) noexcept;
}
