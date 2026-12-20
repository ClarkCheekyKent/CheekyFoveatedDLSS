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
    using Log = void (*)(const char*, ...) noexcept;

    static std::shared_ptr<VulkanFramePresenter> create(const CheekyVulkanMenuBinding& binding,
        XrSession session, const fg::XrFns& xr, CheekyVulkanXrGetFramesV1 get = nullptr, Log log = nullptr) {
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
        result->log = log;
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
        pacing = {};
        running = true;
    }
    void end_session() noexcept {
        bool was_running{};
        {
            std::lock_guard lock(frame_mutex);
            was_running = running;
            running = false;
            in_end = false;
            app_waits = 0;
            waited_timing = {};
            begun_timing = {};
            last_app_time = last_native_time = 0;
        }
        waiters.notify_all();
        if (was_running) log_pacing(true);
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
            const auto can_defer = [&] {
                return requested_phases() && begun_timing.runtime_time > 0 && begun_timing.period > 0 &&
                    (!info || (info->type==XR_TYPE_FRAME_WAIT_INFO && !info->next)) &&
                    state && state->type==XR_TYPE_FRAME_STATE && !state->next;
            };
            waiters.wait(lock,[&]{return !running || (!app_waits && (!in_end || can_defer()));});
            pipelined = begun_timing.app_time != 0;
            ++app_waits;
            if (running && can_defer()) {
                // xrWaitFrame must unblock after the preceding BeginFrame, even
                // if the renderer has not called EndFrame. Predict the next
                // app frame here and reserve its real slot on the submit path.
                const auto& current = begun_timing;
                unsigned intervals = 1;
                if (current.should_render && current.runtime_time > last_native_time &&
                    current.runtime_time < current.app_time) {
                    const auto available = (current.app_time-current.runtime_time-1)/current.period+1;
                    intervals += static_cast<unsigned>(std::min<XrDuration>(available,current.phases));
                }
                const auto next = advance_time(current.runtime_time,current.period,intervals);
                plan_wait(*state,next,current.period,current.should_render,requested_phases(),true);
                ++pacing.predicted_waits;
                return XR_SUCCESS;
            }
        }
        const auto result = xr.wait_frame(session,info,state);
        {
            std::lock_guard lock(frame_mutex);
            if (XR_FAILED(result)) {
                if (app_waits) --app_waits;
                ++pacing.wait_errors;
                pacing.last_wait_error = result;
            } else if (running && state) {
                ++pacing.direct_waits;
                plan_wait(*state,state->predictedDisplayTime,state->predictedDisplayPeriod,state->shouldRender,
                    pipelined?0:requested_phases(),false);
            }
        }
        waiters.notify_all();
        return result;
    }

    XrResult begin_frame(const XrFrameBeginInfo* info) {
        // Normally EndFrame has already reserved this slot. A game can skip
        // EndFrame and begin again to discard the previous rendering frame.
        acquire_deferred_slot(XR_SUCCESS);
        FrameTiming timing;
        {
            std::lock_guard lock(frame_mutex);
            timing = waited_timing;
        }
        const auto result = XR_FAILED(timing.runtime_result) ? timing.runtime_result : xr.begin_frame(session,info);
        if (XR_SUCCEEDED(result) || XR_FAILED(timing.runtime_result)) {
            {
                std::lock_guard lock(frame_mutex);
                if (app_waits) --app_waits;
                if (result==XR_FRAME_DISCARDED) ++pacing.discards;
                waited_timing = {};
                begun_timing = XR_SUCCEEDED(result) ? timing : FrameTiming{};
            }
            waiters.notify_all();
        }
        return result;
    }

    template<class Submit>
    XrResult end_frame(const XrFrameEndInfo* info,const XrCompositionLayerProjection* projection,
        const Target& formats,const fg::StereoAlignment& alignment,Submit&& native) {
        const unsigned requested = flags.load(std::memory_order_acquire);
        FrameTiming timing;
        bool app_has_runtime_wait{};
        const bool cover_gap = reserve_end(timing,(requested>>phase_shift)!=0,app_has_runtime_wait);
        unsigned shown{};
        XrResult result = XR_ERROR_RUNTIME_FAILURE;
        try {
            result = submit_frame(info,projection,formats,alignment,native,requested,timing,cover_gap,app_has_runtime_wait,shown);
        } catch (...) {
            diagnostic.store("Vulkan frame submission failed.",std::memory_order_relaxed);
        }
        if (shown < (requested>>phase_shift)) ++fallback;
        finish_end(result,info?info->displayTime:0,requested);
        return result;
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
        XrDuration period{};
        XrResult runtime_result{XR_SUCCESS};
        unsigned phases{};
        bool should_render{}, deferred{};
    };

    struct PacingCounters {
        std::uint64_t app_ends{}, direct_waits{}, predicted_waits{}, reserved_waits{}, discards{}, wait_errors{}, end_errors{};
        XrDuration max_prediction_error{};
        XrResult last_wait_error{XR_SUCCESS}, last_end_error{XR_SUCCESS};
        std::uint64_t logged_at{};
        unsigned configuration{}, logged_configuration{};
        bool used_processing{};
    };

    template<class Submit>
    XrResult submit_frame(const XrFrameEndInfo* info,const XrCompositionLayerProjection* projection,
        const Target& formats,const fg::StereoAlignment& alignment,Submit& native,unsigned requested,
        const FrameTiming& timing,bool cover_gap,bool app_has_runtime_wait,unsigned& shown) {
        const unsigned pending_phases = requested>>phase_shift;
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
        const unsigned phases = cover_gap && timing.should_render && same_space &&
            timing.runtime_time > previous_native_time && timing.runtime_time < native_time ?
            std::min(pending_phases,timing.phases) : 0;
        const auto result = gpu.prepare(device,eyes,frame,phases,bool(requested&neural));
        if (pending_phases) {
            ++native_count;
            const char* reason = "";
            if (!result.generated) {
                if (app_has_runtime_wait) reason = "A runtime wait was already issued for the next application frame.";
                else if (!same_space || phases) reason = "Waiting for a usable consecutive Vulkan stereo pair.";
                else reason = "No runtime slot is available before the native Vulkan display time.";
            }
            diagnostic.store(reason,std::memory_order_relaxed);
        }
        if (!result.generated && !result.neural) {
            image_lock.unlock();
            return present_native(info);
        }
        // Prepare both chains before consuming the application's frame.
        for (unsigned i=0;i<2;++i) if (!output(i,formats[i],eyes[i].rect.extent)) {
            if (pending_phases) diagnostic.store("Could not create the Vulkan output swapchains.",std::memory_order_relaxed);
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
        const char* phase_skip = "Runtime timing left too little room for generated Vulkan frames.";
        for (unsigned phase=1;phase<=result.generated && should_render && time<native_time;++phase) {
            if (!upload(phase)) {
                phase_skip = "Could not upload the generated Vulkan eye images.";
                break;
            }
            frame_layers.interpolate(previous,previous_views,float(phase)/float(result.generated+1));
            const auto generated_projection = frame_layers.replacement(outputs,true,time);
            XrResult ended;
            { const QueueGuard guard(*this);ended = xr.end_frame(session,generated_projection); }
            if (XR_FAILED(ended)) return ended;
            ++shown;
            ++generated;
            // A pipelined app wait has prediction only. Reserve runtime
            // slots for generated images and the current native image here.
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
        if (shown < result.generated) diagnostic.store(phase_skip,std::memory_order_relaxed);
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
    unsigned requested_phases() const noexcept {
        return flags.load(std::memory_order_acquire)>>phase_shift;
    }

    static XrTime advance_time(XrTime time,XrDuration period,unsigned intervals) noexcept {
        if (!intervals || time <= 0 || period <= 0 || period > (std::numeric_limits<XrTime>::max()-time)/intervals)
            return time;
        return time+period*intervals;
    }

    void plan_wait(XrFrameState& frame,XrTime time,XrDuration period,XrBool32 render,
        unsigned requested,bool deferred) noexcept {
        auto target = time;
        unsigned phases{};
        if (render && last_app_time > 0 && time > last_app_time) {
            target = advance_time(time,period,requested);
            if (target > time) phases = requested;
        }
        if (target <= last_app_time && last_app_time < std::numeric_limits<XrTime>::max())
            target = last_app_time+1;
        frame.predictedDisplayTime = target;
        frame.predictedDisplayPeriod = period;
        if (phases && period <= std::numeric_limits<XrDuration>::max()/(phases+1))
            frame.predictedDisplayPeriod = period*(phases+1);
        frame.shouldRender = render;
        last_app_time = target;
        waited_timing = {time,target,period,XR_SUCCESS,phases,render!=0,deferred};
    }

    bool reserve_end(FrameTiming& timing,bool generate,bool& app_has_runtime_wait) noexcept {
        std::lock_guard lock(frame_mutex);
        timing = begun_timing;
        app_has_runtime_wait = app_waits && !waited_timing.deferred;
        if (!generate || !timing.phases || !running || app_has_runtime_wait || in_end) return false;
        in_end = true;
        return true;
    }

    void acquire_deferred_slot(XrResult prior) {
        XrTime target{};
        {
            std::lock_guard lock(frame_mutex);
            if (!running || !waited_timing.deferred) return;
            target = waited_timing.app_time;
        }
        const XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        const auto result = XR_SUCCEEDED(prior) ? xr.wait_frame(session,&info,&state) : prior;
        std::lock_guard lock(frame_mutex);
        if (!waited_timing.deferred || waited_timing.app_time!=target) return;
        if (XR_SUCCEEDED(result)) {
            ++pacing.reserved_waits;
            const auto predicted = waited_timing.runtime_time;
            if (state.predictedDisplayTime > 0 && predicted > 0) {
                const auto error = std::abs(state.predictedDisplayTime-predicted);
                pacing.max_prediction_error = std::max(pacing.max_prediction_error,error);
            }
        } else if (XR_SUCCEEDED(prior)) {
            ++pacing.wait_errors;
            pacing.last_wait_error = result;
        }
        waited_timing.runtime_time = state.predictedDisplayTime;
        waited_timing.period = state.predictedDisplayPeriod;
        waited_timing.should_render = state.shouldRender != 0;
        waited_timing.runtime_result = result;
        waited_timing.deferred = false;
    }

    void finish_end(XrResult result,XrTime display_time,unsigned requested) {
        bool sample{};
        {
            std::lock_guard lock(frame_mutex);
            begun_timing = {};
            if (XR_SUCCEEDED(result)) last_native_time = display_time;
            else {
                ++pacing.end_errors;
                pacing.last_end_error = result;
            }
            const bool changed = pacing.configuration != requested;
            pacing.configuration = requested;
            pacing.used_processing |= requested != 0;
            ++pacing.app_ends;
            sample = pacing.used_processing && (changed || (pacing.app_ends%64)==0);
        }
        acquire_deferred_slot(result);
        {
            std::lock_guard lock(frame_mutex);
            in_end = false;
        }
        waiters.notify_all();
        if (sample) log_pacing(false);
    }

    void log_pacing(bool ending) noexcept {
        if (!log) return;
        PacingCounters sample;
        {
            std::lock_guard lock(frame_mutex);
            if (!pacing.used_processing) return;
            const auto now = GetTickCount64();
            // Log once when processing starts, at most every ten seconds in
            // steady state, and coalesce rapid settings changes.
            const auto interval = pacing.configuration==pacing.logged_configuration ? 10000U : 2000U;
            if (!ending && pacing.logged_at && now-pacing.logged_at < interval) return;
            pacing.logged_at = now;
            pacing.logged_configuration = pacing.configuration;
            sample = pacing;
        }
        log("Vulkan OpenXR pacing session=%p event=%s fg_phases=%u nr=%u app_ends=%llu direct_waits=%llu "
            "predicted_waits=%llu reserved_waits=%llu generated=%llu fallbacks=%llu discards=%llu "
            "wait_errors=%llu last_wait_error=%d end_errors=%llu last_end_error=%d "
            "max_prediction_error_us=%lld reason=\"%s\"\n",session,ending?"end":"sample",
            sample.configuration>>phase_shift,unsigned(bool(sample.configuration&neural)),
            sample.app_ends,sample.direct_waits,sample.predicted_waits,sample.reserved_waits,
            generated.load(),fallback.load(),sample.discards,sample.wait_errors,int(sample.last_wait_error),
            sample.end_errors,int(sample.last_end_error),sample.max_prediction_error/1000,diagnostic_text());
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
    Log log{};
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
    PacingCounters pacing;
    XrTime last_app_time{},last_native_time{};
    bool running{},in_end{};
};
}
