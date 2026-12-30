#include "vulkan_overlay.hpp"
#include "../shared/startup_diagnostics.hpp"
#include "menu.hpp"
#include "menu_backend.hpp"
#include "overlay_input.hpp"
#include "../src/vulkan_api.hpp"
#include "../src/vulkan_shaders.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_vulkan.h>
#include <backends/imgui_impl_win32.h>
#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND,UINT,WPARAM,LPARAM);
namespace cheeky::standalone {
namespace {
using namespace cheeky::foveated_dlss;
struct Frame {VkCommandPool pool{};VkCommandBuffer command{};VkFence fence{};bool pending{};};
struct Target {VkImageView view{};VkFramebuffer framebuffer{};VkSemaphore finished{};};
struct Renderer {
    Menu menu;
    VulkanDeviceApi api;
    VkSwapchainKHR swapchain{};VkQueue queue{};unsigned family{},serial{};
    VkRenderPass pass{};VkExtent2D extent{};VkFormat format{};VkColorSpaceKHR color_space{};
    std::vector<VkImage> images;
    std::vector<Frame> frames;std::vector<Target> targets;
    HWND window{};InputState* input{};ImGuiContext* context{};
    bool win32_ready{},ready{},poisoned{};
    const void* xr_session{};
    std::unordered_map<VkImage,Target> xr_targets;
    MenuPointerQueue xr_pointer;
    bool xr_pointer_down{};
    ULONGLONG last_present{}, xr_last_draw{};
};
std::mutex mutex;
std::unique_ptr<Renderer> renderer, xr_renderer;
const Renderer* imgui_dispatch_owner{};
struct Context {
    ImGuiContext* previous{ImGui::GetCurrentContext()};
    explicit Context(ImGuiContext* value){ImGui::SetCurrentContext(value);}
    ~Context(){ImGui::SetCurrentContext(previous);}
};
template<class T>T proc(const Renderer& r,const char* name){return reinterpret_cast<T>(r.api.gdpa(r.api.device,name));}
void check(VkResult result){if(result<0)throw result;}
int color_mode(VkFormat f,VkColorSpaceKHR s) {
    if(s==VK_COLOR_SPACE_HDR10_ST2084_EXT)return 2;
    if(s==VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)return 1;
    if(s!=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)return -1;
    return f==VK_FORMAT_R8G8B8A8_SRGB || f==VK_FORMAT_B8G8R8A8_SRGB?3:0;
}
// Dear ImGui stores its loaded Vulkan functions globally. Desktop and XR
// renderers may use different dispatch chains in the same process.
void select_imgui_dispatch(Renderer& r) {
    if (imgui_dispatch_owner == &r) return;
    imgui_dispatch_owner = nullptr;
    if(!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_1,[](const char* name,void* user) {
        auto& a=*static_cast<VulkanDeviceApi*>(user);
        // Physical/instance commands must use the instance dispatcher.
        const auto device=a.gdpa(a.device,name);return device?device:a.gipa(a.instance,name);
    },&r.api,!r.xr_session))throw VK_ERROR_INITIALIZATION_FAILED;
    imgui_dispatch_owner = &r;
}
void wait_menu_frames(Renderer& r) {
    const auto wait=proc<PFN_vkWaitForFences>(r,"vkWaitForFences");
    for(auto& f:r.frames) if(f.pending) {
        wait(r.api.device,1,&f.fence,VK_TRUE,UINT64_MAX);
        f.pending=false;
    }
}
void destroy_target(Renderer& r, Target& target) {
    if(target.framebuffer)proc<PFN_vkDestroyFramebuffer>(r,"vkDestroyFramebuffer")(r.api.device,target.framebuffer,nullptr);
    if(target.view)r.api.DestroyImageView(r.api.device,target.view,nullptr);
    if(target.finished)proc<PFN_vkDestroySemaphore>(r,"vkDestroySemaphore")(r.api.device,target.finished,nullptr);
}
void destroy(Renderer& r) {
    if(r.input){r.input->enabled=false;r.input->open=false;restore_cursor(*r.input,true);}
    // Destruction/recreation is a lifetime boundary. No waits occur on steady
    // frames; a busy overlay frame is simply skipped.
    if(r.xr_session)wait_menu_frames(r);
    else if(r.queue)proc<PFN_vkQueueWaitIdle>(r,"vkQueueWaitIdle")(r.queue);
    if(r.context) {
        Context scope(r.context);
        if (ImGui::GetIO().BackendRendererUserData) {
            select_imgui_dispatch(r);
            ImGui_ImplVulkan_Shutdown();
        }
        if(r.win32_ready)ImGui_ImplWin32_Shutdown();
    }
    if(r.context){auto* previous=ImGui::GetCurrentContext();ImGui::DestroyContext(r.context);if(previous!=r.context)ImGui::SetCurrentContext(previous);r.context=nullptr;}
    for(auto& target:r.targets)destroy_target(r,target);
    for(auto& [image,target]:r.xr_targets)destroy_target(r,target);
    for(auto& f:r.frames) {
        if(f.fence)proc<PFN_vkDestroyFence>(r,"vkDestroyFence")(r.api.device,f.fence,nullptr);
        if(f.pool)proc<PFN_vkDestroyCommandPool>(r,"vkDestroyCommandPool")(r.api.device,f.pool,nullptr);
    }
    if(r.pass)proc<PFN_vkDestroyRenderPass>(r,"vkDestroyRenderPass")(r.api.device,r.pass,nullptr);
    if (imgui_dispatch_owner == &r) imgui_dispatch_owner = nullptr;
}
void initialize_target(Renderer& r, Target& target, VkImage image, VkExtent2D extent) {
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image=image;view.viewType=VK_IMAGE_VIEW_TYPE_2D;view.format=r.format;
    view.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    check(r.api.CreateImageView(r.api.device,&view,nullptr,&target.view));
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass=r.pass;framebuffer.attachmentCount=1;framebuffer.pAttachments=&target.view;
    framebuffer.width=extent.width;framebuffer.height=extent.height;framebuffer.layers=1;
    check(proc<PFN_vkCreateFramebuffer>(r,"vkCreateFramebuffer")(r.api.device,&framebuffer,nullptr,&target.framebuffer));
}
bool initialize_window(Renderer& r) {
    r.context=ImGui::CreateContext();
    Context scope(r.context);
    auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.LogFilename=nullptr;
    io.ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard|ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::StyleColorsDark();
    r.win32_ready=ImGui_ImplWin32_Init(r.window);
    r.input=attach_input(r.window);
    return r.win32_ready && r.input;
}
void initialize_gpu(Renderer& r) {
    select_imgui_dispatch(r);
    VkAttachmentDescription attachment{};attachment.format=r.format;attachment.samples=VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp=r.xr_session?VK_ATTACHMENT_LOAD_OP_CLEAR:VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;attachment.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout=attachment.finalLayout=r.xr_session?VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference color{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};subpass.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;subpass.colorAttachmentCount=1;subpass.pColorAttachments=&color;
    const VkSubpassDependency dependencies[]={
        {VK_SUBPASS_EXTERNAL,0,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0},
        {0,VK_SUBPASS_EXTERNAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0,0}};
    VkRenderPassCreateInfo pi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};pi.attachmentCount=1;pi.pAttachments=&attachment;pi.subpassCount=1;pi.pSubpasses=&subpass;
    pi.dependencyCount=2;pi.pDependencies=dependencies;
    check(proc<PFN_vkCreateRenderPass>(r,"vkCreateRenderPass")(r.api.device,&pi,nullptr,&r.pass));
    r.targets.resize(r.images.size());
    for(unsigned i=0;i<r.images.size();++i) {
        auto& target=r.targets[i];
        initialize_target(r,target,r.images[i],r.extent);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(proc<PFN_vkCreateSemaphore>(r,"vkCreateSemaphore")(r.api.device,&si,nullptr,&target.finished));
    }
    r.frames.resize(r.xr_session?3:r.images.size());
    for(auto& f:r.frames) {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};ci.queueFamilyIndex=r.family;
        check(proc<PFN_vkCreateCommandPool>(r,"vkCreateCommandPool")(r.api.device,&ci,nullptr,&f.pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=f.pool;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;
        check(proc<PFN_vkAllocateCommandBuffers>(r,"vkAllocateCommandBuffers")(r.api.device,&ai,&f.command));
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};fence.flags=VK_FENCE_CREATE_SIGNALED_BIT;
        check(proc<PFN_vkCreateFence>(r,"vkCreateFence")(r.api.device,&fence,nullptr,&f.fence));
    }
    ImGui_ImplVulkan_InitInfo init{};init.ApiVersion=VK_API_VERSION_1_1;init.Instance=r.api.instance;init.PhysicalDevice=r.api.physical;init.Device=r.api.device;
    init.QueueFamily=r.family;init.Queue=r.queue;init.DescriptorPoolSize=64;init.MinImageCount=2;init.ImageCount=static_cast<unsigned>(r.frames.size());
    init.PipelineInfoMain.RenderPass=r.pass;init.PipelineInfoMain.MSAASamples=VK_SAMPLE_COUNT_1_BIT;init.CheckVkResultFn=check;
    using Code=std::span<const std::uint32_t>;
    const Code shaders[]={vulkan_shaders::overlay0,vulkan_shaders::overlay1,vulkan_shaders::overlay2,vulkan_shaders::overlay3};
    const auto shader=shaders[color_mode(r.format,r.color_space)];
    init.CustomShaderFragCreateInfo={VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};init.CustomShaderFragCreateInfo.codeSize=shader.size_bytes();init.CustomShaderFragCreateInfo.pCode=shader.data();
    if(!ImGui_ImplVulkan_Init(&init))throw VK_ERROR_INITIALIZATION_FAILED;
    r.ready=true;
    static std::atomic_flag initialized{};
    if (!initialized.test_and_set(std::memory_order_relaxed))
        cheeky::startup::host_log("STARTUP milestone=overlay_initialized api=Vulkan");
}
}
VkResult overlay_vulkan_present(const CheekyVulkanPresent& p,const OverlayRuntime& runtime) noexcept {
    const auto forward=[&] {return p.next(p.queue,p.present);};
    std::unique_lock lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return forward();
    try {
        // Keep the desktop menu available if the headset has not accepted a
        // menu image. One renderer consumes input while the XR menu is live.
        const auto xr_tick = xr_renderer ? xr_renderer->xr_last_draw : 0;
        if (xr_tick && GetTickCount64() - xr_tick < 500 && xr_renderer->window == p.window &&
            !xr_renderer->poisoned) return forward();
        if(p.size!=sizeof(p) || !p.window || !IsWindowVisible(p.window) ||
            p.image_count<2 || p.extent.width<160 || p.extent.height<100 || color_mode(p.format,p.color_space)<0)return forward();
        if(!foreground(p.window) && (!renderer || renderer->swapchain!=p.swapchain ||
            renderer->api.device!=p.device || renderer->queue!=p.queue))return forward();
        const auto now=GetTickCount64();
        if(renderer && (renderer->swapchain!=p.swapchain || renderer->api.device!=p.device || renderer->queue!=p.queue)) {
            if(now-renderer->last_present<1000)return forward();
            destroy(*renderer);renderer.reset();
        }
        if(!renderer) {
            renderer=std::make_unique<Renderer>();auto& r=*renderer;
            if(!r.api.initialize(p.instance,p.physical,p.device,p.gipa,p.gdpa)) {renderer.reset();return forward();}
            r.swapchain=p.swapchain;r.queue=p.queue;r.family=p.queue_family;r.extent=p.extent;r.format=p.format;r.color_space=p.color_space;r.window=p.window;
            r.images.assign(p.images,p.images+p.image_count);
            if(!initialize_window(r)) {destroy(r);renderer.reset();return forward();}
        }
        auto& r=*renderer;r.last_present=now;
        if(r.poisoned)return forward();
        r.input->enabled=true;poll_overlay_hotkey(*r.input);Context scope(r.context);
        process_overlay_input(*r.input);
        if(!r.input->open){ImGui::GetIO().ClearInputKeys();ImGui::GetIO().ClearInputMouse();return forward();}
        if(!r.ready)initialize_gpu(r);
        else select_imgui_dispatch(r);
        auto& f=r.frames[r.serial%r.frames.size()];
        if(proc<PFN_vkGetFenceStatus>(r,"vkGetFenceStatus")(p.device,f.fence)!=VK_SUCCESS)return forward();
        const auto image=p.present->pImageIndices[p.present_index];if(image>=r.targets.size())return forward();
        auto& target=r.targets[image];
        release_cursor(*r.input);ImGui::GetIO().MouseDrawCursor=true;
        ImGui_ImplVulkan_NewFrame();ImGui_ImplWin32_NewFrame();set_overlay_framebuffer_scale(r.extent.width,r.extent.height);ImGui::NewFrame();
        bool open=r.input->open.load();
        r.menu.draw(runtime, *r.input, "Vulkan", open);
        if(!open){r.input->open=false;restore_cursor(*r.input,true);}
        ImGui::Render();
        check(proc<PFN_vkResetCommandPool>(r,"vkResetCommandPool")(p.device,f.pool,0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(proc<PFN_vkBeginCommandBuffer>(r,"vkBeginCommandBuffer")(f.command,&begin));
        VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};pass.renderPass=r.pass;pass.framebuffer=target.framebuffer;pass.renderArea.extent=r.extent;
        proc<PFN_vkCmdBeginRenderPass>(r,"vkCmdBeginRenderPass")(f.command,&pass,VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(),f.command);
        proc<PFN_vkCmdEndRenderPass>(r,"vkCmdEndRenderPass")(f.command);
        check(proc<PFN_vkEndCommandBuffer>(r,"vkEndCommandBuffer")(f.command));
        // One completion semaphore per swapchain image: reacquiring that image
        // proves the preceding presentation consumed its semaphore.
        std::vector<VkPipelineStageFlags> stages(p.present->waitSemaphoreCount,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.waitSemaphoreCount=p.present->waitSemaphoreCount;submit.pWaitSemaphores=p.present->pWaitSemaphores;submit.pWaitDstStageMask=stages.data();
        submit.commandBufferCount=1;submit.pCommandBuffers=&f.command;submit.signalSemaphoreCount=1;submit.pSignalSemaphores=&target.finished;
        auto present=*p.present;present.waitSemaphoreCount=1;present.pWaitSemaphores=&target.finished;
        check(proc<PFN_vkResetFences>(r,"vkResetFences")(p.device,1,&f.fence));
        const auto submitted=proc<PFN_vkQueueSubmit>(r,"vkQueueSubmit")(p.queue,1,&submit,f.fence);
        if(submitted!=VK_SUCCESS){r.poisoned=true;return submitted;}
        ++r.serial;
        return p.next(p.queue,&present);
    }catch(...) {
        if(renderer)renderer->poisoned=true;
        OutputDebugStringA("Cheeky Vulkan overlay failed; preserving game presentation.\n");
        return forward();
    }
}
long overlay_vulkan_menu_poll(const CheekyVulkanMenuBinding& binding, VkExtent2D& extent) noexcept {
    std::unique_lock lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return E_PENDING;
    try {
        if(!binding.session || !binding.instance || !binding.physical || !binding.device)return S_FALSE;
        if(!xr_renderer) {
            HWND window = renderer && renderer->api.device == binding.device ? renderer->window : binding.window;
            if (!window || !IsWindow(window)) {
                struct Windows { HWND app{}, fallback{}; } windows;
                EnumWindows([](HWND candidate, LPARAM result) -> BOOL {
                    DWORD owner{};
                    GetWindowThreadProcessId(candidate, &owner);
                    RECT rect{};
                    if (owner != GetCurrentProcessId() || !IsWindowVisible(candidate) ||
                        GetWindow(candidate, GW_OWNER) || !GetClientRect(candidate, &rect) ||
                        rect.right < 320 || rect.bottom < 240) return TRUE;
                    auto& windows = *reinterpret_cast<Windows*>(result);
                    if (!windows.fallback || candidate == GetForegroundWindow()) windows.fallback = candidate;
                    // An in-process runtime may create its own preview window.
                    if (GetWindowLongPtrW(candidate, GWLP_HINSTANCE) !=
                        reinterpret_cast<LONG_PTR>(GetModuleHandleW(nullptr))) return TRUE;
                    windows.app = candidate;
                    return FALSE;
                }, reinterpret_cast<LPARAM>(&windows));
                window = windows.app ? windows.app : windows.fallback;
            }
            if (!window) return S_FALSE;
            const auto loader=GetModuleHandleW(L"vulkan-1.dll");
            if(!loader)return S_FALSE;
            const auto gipa=reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader,"vkGetInstanceProcAddr"));
            const auto gdpa=reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(loader,"vkGetDeviceProcAddr"));
            xr_renderer=std::make_unique<Renderer>();
            auto& r=*xr_renderer;
            if(!r.api.initialize(binding.instance,binding.physical,binding.device,gipa,gdpa)) {
                xr_renderer.reset();
                return E_FAIL;
            }
            r.xr_session=binding.session;
            r.family=binding.queue_family;
            proc<PFN_vkGetDeviceQueue>(r,"vkGetDeviceQueue")(binding.device,r.family,binding.queue_index,&r.queue);
            r.window=window;
            if (!r.queue || !initialize_window(r)) {
                destroy(r);
                xr_renderer.reset();
                return E_FAIL;
            }
            // A synchronous title query can block while the window thread waits for rendering.
            char message[96]{};
            std::snprintf(message, sizeof(message), "OpenXR Vulkan menu input window=%p thread=%lu",
                static_cast<void*>(r.window), GetWindowThreadProcessId(r.window, nullptr));
            cheeky::startup::host_log(message);
        }
        auto& r=*xr_renderer;
        if(r.xr_session!=binding.session || r.poisoned)return S_FALSE;
        r.input->enabled=true;
        poll_overlay_hotkey(*r.input);
        if(!r.input->open) {
            r.xr_last_draw=0;
            r.xr_pointer={};
            r.xr_pointer_down=false;
            Context scope(r.context);
            ImGui::GetIO().ClearInputKeys();
            ImGui::GetIO().ClearInputMouse();
            return S_FALSE;
        }
        RECT rect{};
        if(!GetClientRect(r.window,&rect) || rect.right<160 || rect.bottom<100)return S_FALSE;
        extent={static_cast<unsigned>(rect.right),static_cast<unsigned>(rect.bottom)};
        return S_OK;
    } catch (...) {
        if(xr_renderer)xr_renderer->poisoned=true;
        return E_FAIL;
    }
}

long overlay_vulkan_menu_render(const void* session, VkImage image, VkFormat format, VkExtent2D extent,
    const OverlayRuntime& runtime) noexcept {
    std::unique_lock lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return E_PENDING;
    if(!xr_renderer || xr_renderer->xr_session!=session || !image)return E_FAIL;
    auto& r=*xr_renderer;
    if(r.poisoned || !r.input->open)return S_FALSE;
    try {
        Context scope(r.context);
        if(!r.ready) {
            r.format=format;
            r.color_space=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            initialize_gpu(r);
        }
        if(r.format!=format)return E_FAIL;
        select_imgui_dispatch(r);
        auto& frame=r.frames[r.serial%r.frames.size()];
        const auto ready=proc<PFN_vkGetFenceStatus>(r,"vkGetFenceStatus")(r.api.device,frame.fence);
        if(ready==VK_NOT_READY)return E_PENDING;
        check(ready);
        frame.pending=false;
        const auto [target,created]=r.xr_targets.try_emplace(image);
        if(created)initialize_target(r,target->second,image,extent);

        auto& io=ImGui::GetIO();
        const auto desktop_events=ImGui::GetCurrentContext()->InputEventsQueue.Size;
        process_overlay_input(*r.input,unsigned(r.xr_pointer_down));
        release_cursor(*r.input);
        io.MouseDrawCursor=true;
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplWin32_NewFrame();
        apply_desktop_pointer(*r.input,desktop_events);
        set_overlay_framebuffer_scale(extent.width,extent.height);
        MenuPointer pointer{};
        const bool sampled=r.input->headset_pointer && r.xr_pointer.count;
        if(sampled)pointer=r.xr_pointer.pop();
        if(!r.input->headset_pointer)r.xr_pointer={};
        if(sampled || !r.input->headset_pointer) {
            const bool active=controller_pointer_owns(pointer.active,r.xr_pointer_down,
                pointer.down&&!r.xr_pointer_down,GetTickCount64(),
                r.input->desktop_pointer_tick,r.input->desktop_button_down);
            if(active) {
                discard_desktop_pointer_events(desktop_events);
                io.AddFocusEvent(true);
                io.AddMousePosEvent(pointer.x,pointer.y);
            }
            const bool down=active&&pointer.down;
            if(r.xr_pointer_down!=down)io.AddMouseButtonEvent(0,down);
            r.xr_pointer_down=down;
        }
        ImGui::NewFrame();
        bool open=r.input->open.load();
        r.menu.draw(runtime,*r.input,"Vulkan OpenXR",open);
        if(!open) {r.input->open=false;restore_cursor(*r.input,true);}
        ImGui::Render();
        if(!open)return S_FALSE;

        check(proc<PFN_vkResetCommandPool>(r,"vkResetCommandPool")(r.api.device,frame.pool,0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(proc<PFN_vkBeginCommandBuffer>(r,"vkBeginCommandBuffer")(frame.command,&begin));
        const VkClearValue transparent{};
        VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        pass.renderPass=r.pass;pass.framebuffer=target->second.framebuffer;
        pass.renderArea.extent=extent;pass.clearValueCount=1;pass.pClearValues=&transparent;
        proc<PFN_vkCmdBeginRenderPass>(r,"vkCmdBeginRenderPass")(frame.command,&pass,VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(),frame.command);
        proc<PFN_vkCmdEndRenderPass>(r,"vkCmdEndRenderPass")(frame.command);
        check(proc<PFN_vkEndCommandBuffer>(r,"vkEndCommandBuffer")(frame.command));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount=1;submit.pCommandBuffers=&frame.command;
        check(proc<PFN_vkResetFences>(r,"vkResetFences")(r.api.device,1,&frame.fence));
        check(proc<PFN_vkQueueSubmit>(r,"vkQueueSubmit")(r.queue,1,&submit,frame.fence));
        frame.pending=true;
        r.xr_last_draw=GetTickCount64();
        ++r.serial;
        return S_OK;
    } catch (VkResult result) {
        char message[120]{};
        std::snprintf(message, sizeof(message), "OpenXR Vulkan menu GPU work failed (VkResult %d)", int(result));
        cheeky::startup::host_log(message);
        r.poisoned = true;
        return E_FAIL;
    } catch (...) {
        cheeky::startup::host_log("OpenXR Vulkan menu rendering failed");
        r.poisoned = true;
        return E_FAIL;
    }
}

void overlay_vulkan_menu_retire(const void* session, VkImage image) noexcept {
    std::lock_guard lock(mutex);
    if(!xr_renderer || xr_renderer->xr_session!=session)return;
    auto& r=*xr_renderer;
    if(!image) {destroy(r);xr_renderer.reset();return;}
    const auto target=r.xr_targets.find(image);
    if(target==r.xr_targets.end())return;
    wait_menu_frames(r);
    destroy_target(r,target->second);
    r.xr_targets.erase(target);
}

extern "C" __declspec(dllexport) void __cdecl CheekyOpenXRVulkanMenuSetPointer(
    float x, float y, bool down, bool active) noexcept {
    std::lock_guard lock(mutex);
    if(xr_renderer)xr_renderer->xr_pointer.push({x,y,down,active});
}

void overlay_vulkan_destroy(VkDevice device,VkSwapchainKHR swapchain) noexcept {
    try {std::lock_guard lock(mutex);if(renderer && renderer->api.device==device && (!swapchain || renderer->swapchain==swapchain)){destroy(*renderer);renderer.reset();}}catch(...){}
}
}
