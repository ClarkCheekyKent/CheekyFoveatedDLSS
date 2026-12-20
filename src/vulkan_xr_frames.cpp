#include "../shared/vulkan_xr_frame_api.hpp"
#include "vulkan_gpu.hpp"
#include "runtime.hpp"
#include "vulkan_nr.hpp"
#include "vulkan_nr_runtime.hpp"
#include "vulkan_observer.hpp"
#include "vulkan_xr_shaders.hpp"
#include <algorithm>
#include <array>
#include <unordered_map>

namespace cheeky::foveated_dlss {
namespace {
constexpr VkFormat color_format = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat flow_format = VK_FORMAT_R32G32_SFLOAT;
constexpr unsigned max_generated = 3;
constexpr auto color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;

struct FlowParams {
    unsigned width, height, grid_x, grid_y, quality, enabled, pad[2]{};
};
struct BlendParams {
    unsigned width, height;
    float phase, feather, center_x, center_y, fovea_width, fovea_height;
    unsigned foveated, center_method, wide_method, pad{};
};

struct Capture {
    std::array<VulkanImage,2> layers;
    std::uint64_t frame{};
    VkFormat format{};
    unsigned count{};
};
struct Eye {
    std::array<VulkanImage,2> raw, neural;
    std::array<VulkanImage,max_generated> generated;
    std::array<VulkanImage,5> flow;
    std::array<VulkanDispatch,5> flow_dispatch;
    std::array<VulkanDispatch,max_generated> blend;
    VulkanImage depth;
    VulkanNrSlot nr_slot;
    VulkanNrHistory nr_history;
};
bool same_eye(const CheekyVulkanXrEye& a, const CheekyVulkanXrEye& b) noexcept {
    return a.chain == b.chain && a.layer == b.layer &&
        a.rect.offset.x == b.rect.offset.x && a.rect.offset.y == b.rect.offset.y &&
        a.rect.extent.width == b.rect.extent.width && a.rect.extent.height == b.rect.extent.height;
}
FoveationCenter shared_center(const Settings& settings,const CheekyVulkanXrEye& eye,bool use_gaze) noexcept {
    if (use_gaze && settings.center_mode == FoveationCenterMode::openxr_gaze && eye.gaze_valid)
        return {eye.gaze_u,eye.gaze_v};
    if (settings.auto_stereo_alignment)
        return {eye.fixed_u,eye.fixed_v+settings.aligned_height_offset*.5F};
    return {.5F+settings.x_offset*(1-settings.width)*.5F,.5F+settings.height_offset*(1-settings.height)*.5F};
}

class Frames {
public:
    std::shared_ptr<VulkanDeviceApi> api;
    std::shared_ptr<std::recursive_mutex> queue_gate;
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fence{};
    PFN_vkDestroyCommandPool destroy_pool{};
    PFN_vkResetCommandPool reset_pool{};
    PFN_vkDestroyFence destroy_fence{};
    PFN_vkResetFences reset_fences{};
    PFN_vkWaitForFences wait_fences{};
    PFN_vkBeginCommandBuffer begin_commands{};
    PFN_vkEndCommandBuffer end_commands{};
    PFN_vkQueueSubmit submit{};
    PFN_vkCmdBlitImage blit{};
    PFN_vkCmdClearColorImage clear{};
    PFN_vkGetPhysicalDeviceFormatProperties format_properties{};
    std::unordered_map<std::uint64_t, Capture> captures;
    std::array<Eye,2> eyes;
    std::array<CheekyVulkanXrEye,2> previous_eyes{};
    std::array<VkFormat,2> previous_formats{};
    VulkanCompute flow_kernel, blend_kernel;
    VulkanNrPipelines nr_pipelines;
    CheekyVulkanXrResult prepared;
    std::uint64_t previous_frame{};
    unsigned current{};
    bool previous_neural{}, failed{};

    ~Frames() {
        if (!api) return;
        const auto& a = *api;
        if (pool) destroy_pool(a.device,pool,nullptr);
        if (fence) destroy_fence(a.device,fence,nullptr);
        for (auto& [chain,capture] : captures) for (auto& image : capture.layers) image.destroy(a);
        for (auto& eye : eyes) {
            eye.nr_history = {};
            eye.nr_slot.destroy(a);
            for (auto& image : eye.raw) image.destroy(a);
            for (auto& image : eye.neural) image.destroy(a);
            for (auto& image : eye.generated) image.destroy(a);
            for (auto& image : eye.flow) image.destroy(a);
            for (auto& dispatch : eye.flow_dispatch) dispatch.destroy(a);
            for (auto& dispatch : eye.blend) dispatch.destroy(a);
            eye.depth.destroy(a);
        }
        nr_pipelines.destroy(a);
        flow_kernel.destroy(a);
        blend_kernel.destroy(a);
    }

    template<typename Fn> Fn load(const char* name) const noexcept {
        return reinterpret_cast<Fn>(api->gdpa(api->device,name));
    }
    bool setup(const CheekyVulkanMenuBinding& binding) {
        const auto unavailable = [&](const char* reason) {
            trace_event("Vulkan OpenXR device=%p frame processing unavailable: %s",binding.device,reason);
            return false;
        };
        api = vulkan_observed_device(binding.device);
        // The OpenXR binding can carry the loader's VkPhysicalDevice wrapper.
        // The observed VkDevice already identifies the underlying physical device.
        if (!api || api->instance != binding.instance) return unavailable("Vulkan device not observed");
        const auto& a = *api;
        const auto get_queue = load<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
        const auto get_families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            a.gipa(a.instance,"vkGetPhysicalDeviceQueueFamilyProperties"));
        if (!get_queue || !get_families) return unavailable("missing queue entry points");
        unsigned count{};
        get_families(a.physical,&count,nullptr);
        if (binding.queue_family >= count) return unavailable("invalid headset queue family");
        std::vector<VkQueueFamilyProperties> families(count);
        get_families(a.physical,&count,families.data());
        if (binding.queue_family >= count || !(families[binding.queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT) ||
            binding.queue_index >= families[binding.queue_family].queueCount) return unavailable("headset queue lacks compute support");
        get_queue(a.device,binding.queue_family,binding.queue_index,&queue);
        queue_gate = vulkan_queue_gate(queue,a.device);
        if (!queue || !queue_gate) return unavailable("headset queue not observed or protected");
        format_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
            a.gipa(a.instance,"vkGetPhysicalDeviceFormatProperties"));
        const auto create_pool = load<PFN_vkCreateCommandPool>("vkCreateCommandPool");
        const auto create_fence = load<PFN_vkCreateFence>("vkCreateFence");
        destroy_pool = load<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
        reset_pool = load<PFN_vkResetCommandPool>("vkResetCommandPool");
        destroy_fence = load<PFN_vkDestroyFence>("vkDestroyFence");
        reset_fences = load<PFN_vkResetFences>("vkResetFences");
        wait_fences = load<PFN_vkWaitForFences>("vkWaitForFences");
        begin_commands = load<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
        end_commands = load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
        submit = load<PFN_vkQueueSubmit>("vkQueueSubmit");
        blit = load<PFN_vkCmdBlitImage>("vkCmdBlitImage");
        clear = load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage");
        if (!format_properties || !create_pool || !create_fence || !destroy_pool || !reset_pool || !destroy_fence ||
            !reset_fences || !wait_fences || !begin_commands || !end_commands || !submit || !blit || !clear ||
            !supports(color_format)) return unavailable("missing image blit support or command entry points");
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool_info.queueFamilyIndex = binding.queue_family;
        if (create_pool(a.device,&pool_info,nullptr,&pool) != VK_SUCCESS) return unavailable("command pool creation failed");
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        if (vulkan_allocate_private_commands(a.device,&allocate,&command) != VK_SUCCESS) return unavailable("command buffer allocation failed");
        const VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        return create_fence(a.device,&fence_info,nullptr,&fence) == VK_SUCCESS || unavailable("fence creation failed");
    }
    bool supports(VkFormat format) const noexcept {
        switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case color_format: break;
        default: return false;
        }
        VkFormatProperties props{};
        format_properties(api->physical, format, &props);
        constexpr auto needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        return (props.optimalTilingFeatures & needed) == needed;
    }
    bool start() noexcept {
        if (failed || reset_pool(api->device,pool,0) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        return begin_commands(command,&begin) == VK_SUCCESS;
    }
    bool finish() noexcept {
        if (end_commands(command) != VK_SUCCESS || reset_fences(api->device,1,&fence) != VK_SUCCESS) return false;
        VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        info.commandBufferCount = 1;
        info.pCommandBuffers = &command;
        VkResult submitted;
        { std::lock_guard lock(*queue_gate); submitted = submit(queue,1,&info,fence); }
        if (submitted != VK_SUCCESS || wait_fences(api->device,1,&fence,VK_TRUE,UINT64_MAX) != VK_SUCCESS) {
            failed = true;
            return false;
        }
        return true;
    }
    void transfer(const VulkanImageInfo& source,VkRect2D rect,const VulkanImageInfo& dest,
        VkImageLayout source_state,VkImageLayout dest_state) noexcept {
        const auto& a = *api;
        vulkan_barrier(a,command,source,source_state,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        vulkan_barrier(a,command,dest,dest_state,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,source.range.baseArrayLayer,1};
        region.srcOffsets[0] = {rect.offset.x,rect.offset.y,0};
        region.srcOffsets[1] = {rect.offset.x+static_cast<int>(rect.extent.width),
            rect.offset.y+static_cast<int>(rect.extent.height),1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,dest.range.baseArrayLayer,1};
        region.dstOffsets[1] = {static_cast<int>(dest.width),static_cast<int>(dest.height),1};
        blit(command,source.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            dest.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region,VK_FILTER_NEAREST);
        vulkan_barrier(a,command,source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,source_state,
            VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT);
        vulkan_barrier(a,command,dest,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            dest_state==VK_IMAGE_LAYOUT_UNDEFINED?general:dest_state,
            VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT);
    }
    bool capture(const CheekyVulkanXrSource& source, std::uint64_t frame) {
        if (!source.image || !source.extent.width || !source.extent.height || source.layers < 1 ||
            source.layers > 2 || !supports(source.format) || failed) return false;
        if (captures.size() >= 16 && !captures.contains(source.chain)) return false;
        auto& captured = captures[source.chain];
        captured.frame = 0;
        for (unsigned i = 0; i < source.layers; ++i)
            if (!captured.layers[i].create(*api,source.extent.width,source.extent.height,color_format)) return false;
        if (!start()) return false;
        for (unsigned i = 0; i < source.layers; ++i) {
            const VulkanImageInfo from{VK_NULL_HANDLE,source.image,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,i,1},
                source.format,source.extent.width,source.extent.height};
            transfer(from,{{0,0},source.extent},captured.layers[i].ngx.resource.image,color_layout,VK_IMAGE_LAYOUT_UNDEFINED);
        }
        if (!finish()) return false;
        captured.frame = frame;
        captured.format = source.format;
        captured.count = source.layers;
        return true;
    }
    void forget(std::uint64_t chain) noexcept {
        const auto it = captures.find(chain);
        if (it == captures.end()) return;
        for (auto& image : it->second.layers) image.destroy(*api);
        captures.erase(it);
        reset();
    }
    void reset() noexcept {
        previous_frame = 0;
        prepared = {};
        previous_neural = false;
        for (auto& eye : eyes) eye.nr_history.valid = false;
    }
    bool create_flow(Eye& eye,unsigned pass,unsigned width,unsigned height,unsigned percent) {
        const auto size = [percent](unsigned extent) { return (extent*percent+799)/800; };
        return flow_kernel.create(*api,vulkan_shaders::xr_flow,2,"XrFlow") &&
            eye.flow[pass].create(*api,std::max(1U,size(width)),std::max(1U,size(height)),flow_format) &&
            eye.flow_dispatch[pass].create(*api,flow_kernel,sizeof(FlowParams));
    }
    void record_flow(Eye& eye,unsigned pass,unsigned from,unsigned to,unsigned quality,bool motion) {
        const auto& a = *api;
        auto& output = eye.flow[pass];
        vulkan_prepare_image(a,command,output);
        const auto& old = eye.raw[from].ngx.resource.image;
        const VkImageView inputs[]{old.view,eye.raw[to].ngx.resource.image.view};
        const auto& flow = output.ngx.resource.image;
        const FlowParams params{old.width,old.height,flow.width,flow.height,quality,motion?1U:0U};
        eye.flow_dispatch[pass].record(a,command,flow_kernel,inputs,flow.view,&params,sizeof(params),
            (flow.width+7)/8,(flow.height+7)/8);
        vulkan_barrier(a,command,flow,general,general);
    }
    CheekyVulkanXrResult prepare(const CheekyVulkanXrEye* rects,std::uint64_t frame,unsigned generated_phases,bool neural) {
        prepared = {};
        if (failed || !rects) { reset();return {}; }
        auto settings = universal_nr_settings();
        neural = neural && nr_universal_active(settings);
        const auto& a = *api;
        std::array<const Capture*,2> sources{};
        bool history = previous_frame && frame == previous_frame+1;
        for (unsigned i = 0; i < eyes.size(); ++i) {
            const auto& r = rects[i].rect;
            const auto found = captures.find(rects[i].chain);
            if (found == captures.end() || found->second.frame != frame ||
                rects[i].layer >= found->second.count || r.offset.x < 0 || r.offset.y < 0 ||
                !r.extent.width || !r.extent.height) { reset();return {}; }
            sources[i] = &found->second;
            const auto& source = found->second.layers[rects[i].layer].ngx.resource.image;
            if (std::uint64_t(r.offset.x)+r.extent.width > source.width ||
                std::uint64_t(r.offset.y)+r.extent.height > source.height) { reset();return {}; }
            history &= same_eye(rects[i],previous_eyes[i]) && previous_formats[i] == sources[i]->format;
        }
        const unsigned prior = current;
        current = 1-current;
        // A frame presented at native cadence still seeds the next interval.
        const unsigned phases = history && settings.fg.enabled ? std::min(generated_phases,max_generated) : 0;
        const bool optical_nr = neural && settings.nr_universal.motion != 2;
        VulkanNgxCallbacks callbacks;
        NgxResult result{};
        const bool run_nr = neural && vulkan_nr_runtime(a,callbacks,result);
        const bool share_flow = run_nr && optical_nr && phases && settings.nr_universal.share_optical;
        bool prepare_fg = phases && blend_kernel.create(a,vulkan_shaders::xr_interpolate,6,"XrInterpolate");
        bool prepare_nr = run_nr;
        for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& eye = eyes[i];
            const auto w = rects[i].rect.extent.width, h = rects[i].rect.extent.height;
            if (!eye.raw[current].create(a,w,h,color_format)) { reset();return {}; }
            if (prepare_fg) {
                const auto& fg = settings.fg;
                const auto focus = fg.optical.center_percent * fg.resolution_percent / 100;
                const auto wide = fg.optical.peripheral_percent * fg.peripheral_percent / 100;
                for (unsigned pass = 0; pass < 4 && prepare_fg; ++pass)
                    prepare_fg = create_flow(eye,pass,w,h,pass < 2 ? focus : wide);
                for (unsigned phase = 0; phase < phases && prepare_fg; ++phase)
                    prepare_fg = eye.generated[phase].create(a,w,h,color_format) &&
                        eye.blend[phase].create(a,blend_kernel,sizeof(BlendParams));
            }
            if (prepare_nr) prepare_nr = eye.neural[current].create(a,w,h,color_format) &&
                eye.depth.create(a,1,1,VK_FORMAT_R32_SFLOAT) &&
                create_flow(eye,4,w,h,optical_nr ? settings.nr_universal.optical_percent : 1);
        }
        if (!start()) { reset();return {}; }
        bool neural_complete = prepare_nr;
        for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& eye = eyes[i];
            const auto& r = rects[i];
            auto& raw = eye.raw[current].ngx.resource.image;
            transfer(sources[i]->layers[r.layer].ngx.resource.image,r.rect,raw,general,VK_IMAGE_LAYOUT_UNDEFINED);
            if (prepare_fg) {
                for (unsigned f = 0; f < 4; ++f)
                    record_flow(eye,f,f%2?current:prior,f%2?prior:current,
                        f < 2 ? settings.fg.optical.center_preset : settings.fg.optical.peripheral_preset,true);
            }
            if (!prepare_nr) { eye.nr_history.valid = false;continue; }
            const unsigned guide = share_flow && prepare_fg ? 1U : 4U;
            if (guide == 4) record_flow(eye,4,current,history&&optical_nr?prior:current,
                settings.nr_universal.optical_preset,history&&optical_nr);
            auto& color = eye.neural[current].ngx;
            transfer(raw,{{0,0},{raw.width,raw.height}},color.resource.image,general,VK_IMAGE_LAYOUT_UNDEFINED);
            vulkan_prepare_image(a,command,eye.depth);
            const VkClearColorValue flat{{.5F,.5F,.5F,1.F}};
            const auto& depth = eye.depth.ngx.resource.image;
            clear(command,depth.image,general,&flat,1,&depth.range);
            vulkan_barrier(a,command,depth,general,general);
            DlssFrameContract contract;
            contract.render_width = contract.output_width = raw.width;
            contract.render_height = contract.output_height = raw.height;
            contract.motion_vector_scale_x = static_cast<float>(raw.width);
            contract.motion_vector_scale_y = static_cast<float>(raw.height);
            contract.create_flags = sources[i]->format==color_format ? 1U : 0U;
            contract.reset = !history;
            const auto center = shared_center(settings,r,!nr_eye_tracking_disabled(settings));
            neural_complete &= vulkan_nr(a,command,contract,settings,nullptr,&center,color,eye.depth.ngx,
                eye.flow[guide].ngx,nr_pipelines,eye.nr_slot,eye.nr_history,callbacks,result);
        }
        if (prepare_fg) for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& eye = eyes[i];
            const auto& r = rects[i];
            const bool use_neural = neural_complete && previous_neural;
            const auto& images = use_neural ? eye.neural : eye.raw;
            const auto& new_view = images[current].ngx.resource.image;
            const VkImageView inputs[]{images[prior].ngx.resource.image.view,new_view.view,
                eye.flow[0].ngx.resource.image.view,eye.flow[1].ngx.resource.image.view,
                eye.flow[2].ngx.resource.image.view,eye.flow[3].ngx.resource.image.view};
            const auto& fg = settings.fg;
            const auto center = fg.match_sr_region ? shared_center(settings,r,true) :
                FoveationCenter{.5F+fg.x*(1-fg.width)*.5F,.5F+fg.y*(1-fg.height)*.5F};
            const float width = fg.match_sr_region?settings.width:fg.width;
            const float height = fg.match_sr_region?settings.height:fg.height;
            const float u = std::clamp(center.u,width*.5F,1-width*.5F);
            const float v = std::clamp(center.v,height*.5F,1-height*.5F);
            for (unsigned phase = 0; phase < phases; ++phase) {
                auto& output = eye.generated[phase];
                vulkan_prepare_image(a,command,output);
                BlendParams blend{new_view.width,new_view.height,float(phase+1)/(phases+1),
                    fg.match_sr_region?settings.transition_width:fg.feather,u,v,
                    width,height,
                    fg.foveated?1U:0U,cheeky_fg_without_game(fg.center_method),cheeky_fg_without_game(fg.peripheral_method)};
                eye.blend[phase].record(a,command,blend_kernel,inputs,output.ngx.resource.image.view,&blend,sizeof(blend),
                    (new_view.width+7)/8,(new_view.height+7)/8);
                vulkan_barrier(a,command,output.ngx.resource.image,general,general);
            }
        }
        if (!finish()) { reset();return {}; }
        previous_frame = frame;
        previous_neural = neural_complete;
        for (unsigned i = 0; i < eyes.size(); ++i) { previous_eyes[i] = rects[i];previous_formats[i] = sources[i]->format; }
        prepared = {prepare_fg?phases:0,neural_complete,neural_complete && prepare_fg && share_flow};
        return prepared;
    }
    bool upload(const CheekyVulkanXrOutput* targets,unsigned phase) {
        if (!targets || (phase ? phase > prepared.generated : !prepared.neural) || !start()) return false;
        for (unsigned i = 0; i < eyes.size(); ++i) {
            const auto& target = targets[i];
            const auto& source = phase ? eyes[i].generated[phase-1].ngx.resource.image :
                eyes[i].neural[current].ngx.resource.image;
            const VulkanImageInfo dest{VK_NULL_HANDLE,target.image,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1},
                target.format,target.extent.width,target.extent.height};
            transfer(source,{{0,0},{source.width,source.height}},dest,general,color_layout);
        }
        return finish();
    }
};
}
}

extern "C" __declspec(dllexport) bool CheekyVulkanXR_GetFramesV1(CheekyVulkanXrFramesV1* out) noexcept {
    using cheeky::foveated_dlss::Frames;
    if (!out || out->size != sizeof(*out)) return false;
    out->create = [](const CheekyVulkanMenuBinding* binding) noexcept -> void* {
        try { auto frames = std::make_unique<Frames>();return binding && frames->setup(*binding) ? frames.release() : nullptr; }
        catch (...) { return nullptr; }
    };
    out->destroy = [](void* state) noexcept { delete static_cast<Frames*>(state); };
    out->supports = [](void* state,VkFormat format) noexcept { return static_cast<Frames*>(state)->supports(format); };
    out->capture = [](void* state,const CheekyVulkanXrSource* source,std::uint64_t frame) noexcept {
        try { return static_cast<Frames*>(state)->capture(*source,frame); } catch (...) { return false; }
    };
    out->forget = [](void* state,std::uint64_t chain) noexcept { static_cast<Frames*>(state)->forget(chain); };
    out->prepare = [](void* state,const CheekyVulkanXrEye* eyes,std::uint64_t frame,unsigned generated_phases,bool nr) noexcept -> CheekyVulkanXrResult {
        auto& frames = *static_cast<Frames*>(state);
        try { return frames.prepare(eyes,frame,generated_phases,nr); } catch (...) { frames.reset();return {}; }
    };
    out->upload = [](void* state,const CheekyVulkanXrOutput* eyes,unsigned phase) noexcept {
        return static_cast<Frames*>(state)->upload(eyes,phase);
    };
    out->reset = [](void* state) noexcept { static_cast<Frames*>(state)->reset(); };
    out->lock_queue = [](void* state) noexcept { static_cast<Frames*>(state)->queue_gate->lock(); };
    out->unlock_queue = [](void* state) noexcept { static_cast<Frames*>(state)->queue_gate->unlock(); };
    out->tick = [](void* state,bool running) noexcept {
        const auto& frames = *static_cast<Frames*>(state);
        cheeky::foveated_dlss::vulkan_runtime_xr_frame(running?frames.api->device:VK_NULL_HANDLE,running?frames.queue:VK_NULL_HANDLE);
    };
    return true;
}
