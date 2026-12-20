#pragma once

#include "../shared/vulkan_xr_frame_api.hpp"
#include "../shared/cheeky_fg_bridge.hpp"
#include "../shared/cheeky_nr_universal.hpp"
#include "fg_present.hpp"
#include <cmath>
#include <condition_variable>
#include <limits>

namespace cheeky::openxr {
class VulkanFramePresenter {
public:
    struct OutputChain {
        XrSwapchain handle{XR_NULL_HANDLE};
        std::vector<XrSwapchainImageVulkanKHR> images;
        VkFormat format{};
        VkExtent2D extent{};
        bool failed{};
    };
    using Target = std::array<VkFormat,2>;

    static std::shared_ptr<VulkanFramePresenter> create(const CheekyVulkanMenuBinding& binding,
        XrSession session, const fg::XrFns& xr, CheekyVulkanXrGetFramesV1 get = nullptr) {
        if (!xr.create || !xr.destroy || !xr.enumerate || !xr.acquire || !xr.wait_image ||
            !xr.release || !xr.wait_frame || !xr.begin_frame || !xr.end_frame) return {};
        if (!get) {
            const auto dll = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
            if (dll) get = reinterpret_cast<CheekyVulkanXrGetFramesV1>(GetProcAddress(dll,"CheekyVulkanXR_GetFramesV1"));
        }
        if (!get) return {};
        auto result = std::make_shared<VulkanFramePresenter>();
        result->session = session;
        result->xr = xr;
        if (!get(&result->gpu)) return {};
        result->device = result->gpu.create(&binding);
        return result->device ? result : nullptr;
    }
    ~VulkanFramePresenter() { close(); }

    void tick() noexcept {
        std::lock_guard lock(images_mutex);
        if (device && gpu.tick) gpu.tick(device,true);
    }
    void configure(bool fg,bool nr,unsigned multiplier=2) noexcept {
        const unsigned phases = fg ? std::clamp(multiplier,2U,4U)-1 : 0;
        flags.store((phases<<phase_shift)|(nr?neural:0U),std::memory_order_release);
        if (!fg) diagnostic.store("",std::memory_order_relaxed);
    }
    bool supports(VkFormat format) noexcept {
        std::lock_guard lock(images_mutex);
        return device && gpu.supports(device,format);
    }
    void capture(const CheekyVulkanXrSource& source) noexcept {
        if (!flags.load(std::memory_order_acquire)) return;
        std::lock_guard lock(images_mutex);
        if (device) gpu.capture(device,&source,serial);
    }
    void forget(XrSwapchain chain) noexcept {
        std::lock_guard lock(images_mutex);
        if (device) gpu.forget(device,reinterpret_cast<std::uint64_t>(chain));
    }
    void begin_session() noexcept {
        std::lock_guard lock(frame_mutex);
        running = true;
    }
    void end_session() noexcept {
        {
            std::lock_guard lock(frame_mutex);
            running = false;
            in_end = false;
            app_waits = 0;
            waited_timing = {};
            begun_timing = {};
            last_app_time = 0;
        }
        waiters.notify_all();
        std::lock_guard lock(images_mutex);
        if (device) gpu.reset(device);
        if (device && gpu.tick) gpu.tick(device,false);
        previous_space = XR_NULL_HANDLE;
        configure(false,false);
    }
    void close() noexcept {
        end_session();
        std::lock_guard lock(images_mutex);
        if (!device) return;
        for (auto& output : outputs) destroy(output);
        gpu.destroy(device);
        device = nullptr;
    }
    XrResult wait_frame(const XrFrameWaitInfo* info,XrFrameState* state) {
        bool pipelined{};
        {
            std::unique_lock lock(frame_mutex);
            waiters.wait(lock,[&]{return !running || !in_end;});
            pipelined = app_waits || begun_timing.app_time;
            ++app_waits;
        }
        const auto result = xr.wait_frame(session,info,state);
        std::lock_guard lock(frame_mutex);
        if (XR_FAILED(result)) {
            if (app_waits) --app_waits;
        } else if (running && state) {
            const auto runtime_time = state->predictedDisplayTime;
            const auto period = state->predictedDisplayPeriod;
            const unsigned requested_phases = flags.load(std::memory_order_acquire)>>phase_shift;
            const unsigned phases = !pipelined && last_app_time > 0 && runtime_time > last_app_time &&
                state->shouldRender && requested_phases && period > 0 &&
                period <= (std::numeric_limits<XrTime>::max()-runtime_time)/requested_phases ?
                requested_phases : 0;
            // Give the app the target for its native image. The unadjusted
            // runtime prediction is available for a generated image if this
            // frame ends without a pipelined app wait. After a skipped
            // interval, let the runtime catch up before reserving more time.
            XrTime target = runtime_time+period*phases;
            if (target <= last_app_time && last_app_time < std::numeric_limits<XrTime>::max())
                target = last_app_time+1;
            if (phases && period > 0 && period <= std::numeric_limits<XrDuration>::max()/(phases+1))
                state->predictedDisplayPeriod = period*(phases+1);
            state->predictedDisplayTime = target;
            last_app_time = target;
            waited_timing = {runtime_time,target,phases,pipelined};
        }
        return result;
    }
    XrResult begin_frame(const XrFrameBeginInfo* info) {
        FrameTiming timing;
        {
            std::lock_guard lock(frame_mutex);
            timing = waited_timing;
        }
        const auto result = xr.begin_frame(session,info);
        if (XR_SUCCEEDED(result)) {
            std::lock_guard lock(frame_mutex);
            if (app_waits) --app_waits;
            begun_timing = timing;
            // The runtime can wake the next app wait from inside BeginFrame.
            if (waited_timing.app_time==timing.app_time) waited_timing = {};
        }
        return result;
    }

    template<class Submit>
    XrResult end_frame(const XrFrameEndInfo* info,const XrCompositionLayerProjection* projection,
        const Target& formats,const fg::StereoAlignment& alignment,Submit&& native) {
        const unsigned requested = flags.load(std::memory_order_acquire);
        const unsigned pending_phases = requested>>phase_shift;
        FrameTiming timing;
        // A pipelined wait has already claimed the next runtime slot.
        // Without exclusive ownership, keep the current pair as history only.
        bool app_has_wait{};
        const bool cover_gap = reserve_end(timing,pending_phases!=0,app_has_wait);
        const EndReservation reserved{this,cover_gap};
        std::unique_lock image_lock(images_mutex);
        const std::uint64_t frame = serial++;
        const auto present_native = [&](const XrFrameEndInfo* next,bool evaluated=false,bool shared_flow=false) {
            const auto submitted = native(next);
            if (requested&neural) report_nr(evaluated && XR_SUCCEEDED(submitted),shared_flow);
            return submitted;
        };
        if (!device || !requested || !info || !projection || projection->viewCount != 2 ||
            !formats[0] || !formats[1] || !compatible_views(*projection)) {
            if (device) gpu.reset(device);
            previous_space = XR_NULL_HANDLE;
            if (pending_phases) {
                diagnostic.store("Waiting for a compatible Vulkan stereo projection.",std::memory_order_relaxed);
                ++fallback;
            }
            image_lock.unlock();
            return present_native(info);
        }
        const auto previous_native_time = previous_time;
        const bool same_space = previous_space==projection->space && previous_native_time<info->displayTime;
        if (!same_space) gpu.reset(device);
        const auto previous = previous_views;
        previous_views = {projection->views[0],projection->views[1]};
        previous_space = projection->space;
        previous_time = info->displayTime;
        CheekyVulkanXrEye eyes[2]{};
        for (unsigned i=0;i<2;++i) {
            const auto& view = projection->views[i].subImage;
            const auto& rect = view.imageRect;
            eyes[i].chain = reinterpret_cast<std::uint64_t>(view.swapchain);
            eyes[i].layer = view.imageArrayIndex;
            eyes[i].rect = {{rect.offset.x,rect.offset.y},
                {static_cast<unsigned>(rect.extent.width),static_cast<unsigned>(rect.extent.height)}};
            if (alignment.valid && std::isfinite(alignment.u[i]) && std::isfinite(alignment.v[i])) {
                eyes[i].fixed_u = alignment.u[i];
                eyes[i].fixed_v = alignment.v[i];
            }
            eyes[i].gaze_valid = alignment.gaze_valid && std::isfinite(alignment.gaze_u[i]) && std::isfinite(alignment.gaze_v[i]);
            eyes[i].gaze_u = alignment.gaze_u[i];
            eyes[i].gaze_v = alignment.gaze_v[i];
        }
        const auto native_time = std::min(timing.app_time,info->displayTime);
        const unsigned phases = cover_gap && same_space && timing.runtime_time > previous_native_time &&
            timing.runtime_time < native_time ? std::min(pending_phases,timing.phases) : 0;
        const auto result = gpu.prepare(device,eyes,frame,phases,bool(requested&neural));
        if (pending_phases) {
            ++native_count;
            const char* reason = "";
            if (!result.generated) {
                if (app_has_wait || timing.pipelined) reason = "The application has a pipelined OpenXR wait. Using native cadence.";
                else if (!same_space || phases) reason = "Waiting for a usable consecutive Vulkan stereo pair.";
                else reason = "No runtime slot is available before the native Vulkan display time.";
            }
            diagnostic.store(reason,std::memory_order_relaxed);
        }
        if (!result.generated && !result.neural) {
            if (pending_phases) ++fallback;
            image_lock.unlock();
            return present_native(info);
        }
        // Prepare both chains before consuming the application's frame.
        for (unsigned i=0;i<2;++i) if (!output(i,formats[i],eyes[i].rect.extent)) {
            if (pending_phases) ++fallback;
            image_lock.unlock();
            return present_native(info);
        }
        if (info->layerCount > Frame::max_layers || !info->layers) {
            image_lock.unlock();
            return present_native(info);
        }
        Frame frame_layers(*info,*projection);
        XrTime time = timing.runtime_time;
        bool should_render = true;
        unsigned shown = 0;
        for (unsigned phase=1;phase<=result.generated && should_render && time<native_time;++phase) {
            if (!upload(phase)) break;
            frame_layers.interpolate(previous,previous_views,float(phase)/float(result.generated+1));
            const auto generated_projection = frame_layers.replacement(outputs,true,time);
            XrResult ended;
            { const QueueGuard guard(*this);ended = xr.end_frame(session,generated_projection); }
            if (XR_FAILED(ended)) return ended;
            ++shown;
            ++generated;
            // The app is held at xrWaitFrame until all inserted frames have
            // finished. These waits therefore consume only our runtime slots.
            const XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState next_timing{XR_TYPE_FRAME_STATE};
            const auto waited = xr.wait_frame(session,&wait,&next_timing);
            if (XR_FAILED(waited)) return waited;
            const XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            const auto begun = xr.begin_frame(session,&begin);
            if (XR_FAILED(begun)) return begun;
            should_render = next_timing.shouldRender && next_timing.predictedDisplayTime > time;
            time = next_timing.predictedDisplayTime;
        }
        if (pending_phases && shown != result.generated) ++fallback;
        const XrFrameEndInfo* final = info;
        const bool neural_submitted = result.neural && upload(0);
        if (neural_submitted) {
            frame_layers.eyes = previous_views;
            final = frame_layers.replacement(outputs,false,info->displayTime);
        }
        // All host GPU copies are complete. The regular downstream submission
        // keeps the app's other layers and extensions on the native interval.
        image_lock.unlock();
        return present_native(final,neural_submitted,result.shared_flow);
    }

    CheekyFgStatus status() const noexcept {
        CheekyFgStatus result;
        result.layer_present = result.controls_supported = result.compatible_session = 1;
        const bool enabled = (flags.load(std::memory_order_acquire)>>phase_shift) != 0;
        result.active = enabled;
        result.native_frames = native_count.load();
        result.generated_frames = generated.load();
        result.fallback_frames = fallback.load();
        result.state = !enabled?CheekyFgState::off:result.generated_frames?CheekyFgState::generating:CheekyFgState::waiting_for_history;
        return result;
    }
    const char* diagnostic_text() const noexcept { return diagnostic.load(std::memory_order_relaxed); }
private:
    static constexpr unsigned neural = 1, phase_shift = 1;
    struct FrameTiming {
        XrTime runtime_time{}, app_time{};
        unsigned phases{};
        bool pipelined{};
    };
    static void report_nr(bool evaluated,bool shared_flow) noexcept {
        const auto dll = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
        const auto report = dll ? reinterpret_cast<CheekyNrReportUniversalV1Fn>(
            GetProcAddress(dll,"CheekyNR_ReportUniversalV1")) : nullptr;
        if (!report) return;
        CheekyNrUniversalStatusV1 status;
        status.evaluated[0] = status.evaluated[1] = evaluated;
        status.fallback = !evaluated;
        status.shared_flow = evaluated && shared_flow;
        status.reason = evaluated ? nullptr : "Vulkan headset image or model unavailable";
        report(&status);
    }
    static bool compatible_views(const XrCompositionLayerProjection& projection) noexcept {
        if (!projection.views) return false;
        for (unsigned i=0;i<2;++i) {
            const auto& view = projection.views[i];
            if (view.subImage.imageRect.extent.width <= 0 || view.subImage.imageRect.extent.height <= 0) return false;
            for (auto* ext = static_cast<const XrBaseInStructure*>(view.next);ext;ext=ext->next)
                if (ext->type != XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) return false;
        }
        return true;
    }
    struct Frame {
        static constexpr unsigned max_layers = 64;
        XrFrameEndInfo end;
        XrCompositionLayerProjection projection;
        std::array<const XrCompositionLayerBaseHeader*,max_layers> layers{};
        std::array<const void*,2> eye_extensions;
        std::array<XrCompositionLayerProjectionView,2> eyes;
        Frame(const XrFrameEndInfo& info,const XrCompositionLayerProjection& original)
            : end(info),projection(original),eye_extensions{original.views[0].next,original.views[1].next},
            eyes{original.views[0],original.views[1]} {
            for (unsigned i=0;i<info.layerCount;++i)
                layers[i] = info.layers[i]==reinterpret_cast<const XrCompositionLayerBaseHeader*>(&original) ?
                    reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection) : info.layers[i];
            projection.views=eyes.data();
            end.layers=layers.data();
        }
        const XrFrameEndInfo* replacement(const std::array<OutputChain,2>& outputs,bool generated,XrTime time) {
            end.displayTime=time;
            end.next=generated?nullptr:extensions;
            for (unsigned i=0;i<2;++i) {
                eyes[i].subImage={outputs[i].handle,{{0,0},{static_cast<int>(outputs[i].extent.width),
                    static_cast<int>(outputs[i].extent.height)}},0};
                eyes[i].next=generated?nullptr:eye_extensions[i];
            }
            return &end;
        }
        void interpolate(const std::array<XrCompositionLayerProjectionView,2>& previous,
            const std::array<XrCompositionLayerProjectionView,2>& current,float phase) noexcept {
            for (unsigned eye=0;eye<2;++eye) {
                const auto a=previous[eye].pose,b=current[eye].pose;
                const auto q=a.orientation,r=b.orientation;
                const float sign=q.x*r.x+q.y*r.y+q.z*r.z+q.w*r.w < 0 ? -1.F : 1.F;
                XrQuaternionf mixed{std::lerp(q.x,sign*r.x,phase),std::lerp(q.y,sign*r.y,phase),
                    std::lerp(q.z,sign*r.z,phase),std::lerp(q.w,sign*r.w,phase)};
                if (fg::alignment_rotation(mixed)) eyes[eye].pose.orientation=mixed;
                eyes[eye].pose.position={std::lerp(a.position.x,b.position.x,phase),
                    std::lerp(a.position.y,b.position.y,phase),std::lerp(a.position.z,b.position.z,phase)};
            }
        }
        const void* extensions{end.next};
    };
    struct QueueGuard {
        explicit QueueGuard(VulkanFramePresenter& value):owner(value) { owner.gpu.lock_queue(owner.device); }
        ~QueueGuard() { owner.gpu.unlock_queue(owner.device); }
        VulkanFramePresenter& owner;
    };
    struct EndReservation {
        VulkanFramePresenter* owner;
        bool active;
        ~EndReservation() { if (active) owner->release_end(); }
    };
    bool reserve_end(FrameTiming& timing,bool generate,bool& app_has_wait) noexcept {
        std::lock_guard lock(frame_mutex);
        timing = begun_timing;
        begun_timing = {};
        app_has_wait = app_waits != 0;
        if (!generate || !timing.phases || !running || app_has_wait || in_end) return false;
        in_end = true;
        return true;
    }
    void release_end() noexcept {
        { std::lock_guard lock(frame_mutex);in_end = false; }
        waiters.notify_all();
    }
    void destroy(OutputChain& chain) noexcept {
        if (chain.handle) { const QueueGuard guard(*this);xr.destroy(chain.handle); }
        chain = {};
    }
    bool output(unsigned index,VkFormat format,VkExtent2D extent) noexcept {
        auto& out = outputs[index];
        if (out.handle && !out.failed && out.format == format &&
            out.extent.width==extent.width && out.extent.height==extent.height) return true;
        destroy(out);
        XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        create.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        create.format=format;create.width=extent.width;create.height=extent.height;
        create.faceCount=create.mipCount=create.arraySize=create.sampleCount=1;
        { const QueueGuard guard(*this);if (XR_FAILED(xr.create(session,&create,&out.handle))) return false; }
        unsigned count{};
        if (XR_FAILED(xr.enumerate(out.handle,0,&count,nullptr)) || !count || count>32) { destroy(out);return false; }
        try { out.images.assign(count,{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR}); }
        catch (...) { destroy(out);return false; }
        if (XR_FAILED(xr.enumerate(out.handle,count,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(out.images.data())))) {
            destroy(out);return false;
        }
        out.images.resize(count);out.format=format;out.extent=extent;
        return true;
    }
    bool upload(unsigned phase) noexcept {
        std::array<CheekyVulkanXrOutput,2> targets{};
        unsigned waited{};
        for (unsigned i=0;i<2;++i) {
            auto& output = outputs[i];
            unsigned index{};
            const XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            XrResult acquired;
            { const QueueGuard guard(*this);acquired=xr.acquire(output.handle,&acquire,&index); }
            if (XR_FAILED(acquired)) { output.failed=true;break; }
            const XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO,nullptr,XR_INFINITE_DURATION};
            if (xr.wait_image(output.handle,&wait)!=XR_SUCCESS || index >= output.images.size()) { output.failed=true;break; }
            targets[i] = {output.images[index].image,output.format,output.extent};
            ++waited;
        }
        bool okay = waited==2 && gpu.upload(device,targets.data(),phase);
        {
            const QueueGuard guard(*this);
            const XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            for (unsigned i=0;i<waited;++i) {
                if (XR_FAILED(xr.release(outputs[i].handle,&release))) { outputs[i].failed=true;okay=false; }
            }
        }
        return okay;
    }
    fg::XrFns xr{};
    XrSession session{XR_NULL_HANDLE};
    CheekyVulkanXrFramesV1 gpu{};
    void* device{};
    std::array<OutputChain,2> outputs;
    std::mutex images_mutex,frame_mutex;
    std::condition_variable waiters;
    std::atomic<unsigned> flags{};
    std::atomic<const char*> diagnostic{""};
    std::atomic<std::uint64_t> native_count{},generated{},fallback{};
    std::array<XrCompositionLayerProjectionView,2> previous_views{};
    XrSpace previous_space{XR_NULL_HANDLE};
    XrTime previous_time{};
    std::uint64_t serial{1};
    unsigned app_waits{};
    FrameTiming waited_timing, begun_timing;
    XrTime last_app_time{};
    bool running{},in_end{};
};
}
