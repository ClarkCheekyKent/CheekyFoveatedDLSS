#pragma once

#include <future>

namespace vulkan_frames_fixture {
struct Trace {
    unsigned waits{}, begins{}, ends{}, releases{}, destroys{}, resets{}, captures{};
    unsigned app_pending{}, generated_requested{};
    bool neural_requested{}, permit_upload{true}, render{true}, began{};
    XrTime time{100};
    XrDuration next_wait_step{10};
    CheekyVulkanXrResult output{};
    std::vector<unsigned> phases;
    std::vector<XrTime> times;
    std::vector<XrSwapchain> submitted;
    std::vector<const void*> depth;
    std::vector<float> positions;
};
inline Trace trace;
inline XrResult XRAPI_CALL wait(XrSession,const XrFrameWaitInfo*,XrFrameState* frame) {
    ++trace.waits;++trace.app_pending;
    frame->predictedDisplayTime=trace.time+=std::exchange(trace.next_wait_step,10);
    frame->predictedDisplayPeriod=10;
    frame->shouldRender=trace.render;
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL begin(XrSession,const XrFrameBeginInfo*) {
    check(trace.app_pending,"Vulkan FG begins exactly one waited frame");
    --trace.app_pending;
    ++trace.begins;
    return std::exchange(trace.began,true) ? XR_FRAME_DISCARDED : XR_SUCCESS;
}
inline XrResult XRAPI_CALL end(XrSession,const XrFrameEndInfo* info) {
    check(trace.began,"Vulkan FG ends only a begun frame");
    trace.began=false;++trace.ends;trace.times.push_back(info->displayTime);
    if (!info->layerCount) return XR_SUCCESS;
    check(info->layerCount==2 && info->layers[1]->type==XR_TYPE_COMPOSITION_LAYER_QUAD,
        "Vulkan frame replacement keeps auxiliary layers");
    const auto& projection=*reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
    trace.submitted.push_back(projection.views[0].subImage.swapchain);
    trace.depth.push_back(projection.views[0].next);
    trace.positions.push_back(projection.views[0].pose.position.x);
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL create(XrSession,const XrSwapchainCreateInfo* info,XrSwapchain* out) {
    static std::uintptr_t next=100;
    check(info->sampleCount==1 && (info->usageFlags&XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT),
        "Vulkan FG output requests uploadable color images");
    *out=reinterpret_cast<XrSwapchain>(++next);return XR_SUCCESS;
}
inline XrResult XRAPI_CALL destroy(XrSwapchain) { ++trace.destroys;return XR_SUCCESS; }
inline XrResult XRAPI_CALL enumerate(XrSwapchain chain,unsigned capacity,unsigned* count,XrSwapchainImageBaseHeader* image) {
    *count=1;
    if (capacity) reinterpret_cast<XrSwapchainImageVulkanKHR*>(image)->image=reinterpret_cast<VkImage>(chain);
    return XR_SUCCESS;
}
inline XrResult XRAPI_CALL acquire(XrSwapchain,const XrSwapchainImageAcquireInfo*,unsigned* index) { *index=0;return XR_SUCCESS; }
inline XrResult XRAPI_CALL wait_image(XrSwapchain,const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
inline XrResult XRAPI_CALL release(XrSwapchain,const XrSwapchainImageReleaseInfo*) { ++trace.releases;return XR_SUCCESS; }

inline bool gpu(CheekyVulkanXrFramesV1* fns) noexcept {
    fns->create=[](const CheekyVulkanMenuBinding*) noexcept -> void* {return &trace;};
    fns->destroy=[](void*) noexcept {};
    fns->supports=[](void*,VkFormat) noexcept {return true;};
    fns->capture=[](void*,const CheekyVulkanXrSource*,std::uint64_t frame) noexcept {
        if(frame)++trace.captures;return true;
    };
    fns->forget=[](void*,std::uint64_t) noexcept {};
    fns->prepare=[](void*,const CheekyVulkanXrEye*,std::uint64_t,unsigned phases,bool nr) noexcept {
        trace.generated_requested+=phases!=0;trace.neural_requested=nr;
        return CheekyVulkanXrResult{std::min(phases,trace.output.generated),nr&&trace.output.neural};
    };
    fns->upload=[](void*,const CheekyVulkanXrOutput*,unsigned phase) noexcept {
        trace.phases.push_back(phase);return trace.permit_upload;
    };
    fns->reset=[](void*) noexcept {++trace.resets;};
    fns->lock_queue=[](void*) noexcept {};
    fns->unlock_queue=[](void*) noexcept {};
    return true;
}
inline void run() {
    using cheeky::openxr::VulkanFramePresenter;
    trace={};
    const auto session=reinterpret_cast<XrSession>(1);
    cheeky::fg::XrFns fns{};
    fns.create=create;fns.destroy=destroy;fns.enumerate=enumerate;fns.acquire=acquire;
    fns.wait_image=wait_image;fns.release=release;fns.wait_frame=wait;fns.begin_frame=begin;fns.end_frame=end;
    const auto presenter=VulkanFramePresenter::create({},session,fns,gpu);
    check(bool(presenter),"Create a Vulkan frame presenter without a simulator");
    presenter->begin_session();presenter->configure(true,true,3);
    XrCompositionLayerDepthInfoKHR depth{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
    XrCompositionLayerProjectionView eyes[2]{{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const auto app_chain=reinterpret_cast<XrSwapchain>(30);
    for (auto& eye:eyes) {
        eye.subImage={app_chain,{{0,0},{64,64}},0};eye.pose.orientation.w=1;eye.next=&depth;
    }
    XrCompositionLayerProjection stereo{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    stereo.space=reinterpret_cast<XrSpace>(2);stereo.viewCount=2;stereo.views=eyes;
    const XrCompositionLayerQuad ui{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[]{reinterpret_cast<const XrCompositionLayerBaseHeader*>(&stereo),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ui)};
    XrFrameEndInfo submission{XR_TYPE_FRAME_END_INFO,nullptr,0,XR_ENVIRONMENT_BLEND_MODE_OPAQUE,2,layers};
    const XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
    const XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    XrFrameState state{XR_TYPE_FRAME_STATE};
    const auto wait_and_begin=[&] {
        check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS,"Wait for an app frame");
        check(presenter->begin_frame(&begin_info)==XR_SUCCESS,"Begin an app frame");
        submission.displayTime=state.predictedDisplayTime;
    };
    const auto submit=[&](const VulkanFramePresenter::Target& formats) {
        return presenter->end_frame(&submission,&stereo,formats,{},[&](const auto* info){return end(session,info);});
    };
    const VulkanFramePresenter::Target formats{VK_FORMAT_R8G8B8A8_SRGB,VK_FORMAT_R8G8B8A8_SRGB};
    trace.output={2,true};
    wait_and_begin();
    presenter->capture({});
    check(submit(formats)==XR_SUCCESS && trace.captures==1 && trace.phases==std::vector<unsigned>{0} &&
        trace.waits==1 && trace.ends==1 && trace.depth.back()==&depth,
        "The first stereo interval can present Universal NR at native cadence");
    wait_and_begin();
    check(state.predictedDisplayTime==140 && state.predictedDisplayPeriod==30,
        "Vulkan wait predicts the native display time after its two optional generated slots");
    for (auto& eye:eyes) eye.pose.position.x=3;
    check(submit(formats)==XR_SUCCESS && trace.waits==4 && trace.begins==4 && trace.ends==4 && trace.releases==8 &&
        trace.phases==std::vector<unsigned>{0,1,2,0},
        "Vulkan FG presents two generated samples before the current NR image");
    check(trace.times==std::vector<XrTime>{110,120,130,140} &&
        trace.depth==std::vector<const void*>{&depth,nullptr,nullptr,&depth} &&
        trace.positions==std::vector<float>{0,1,2,3},
        "Vulkan FG advances runtime time, interpolates poses and keeps native depth");
    wait_and_begin();
    for (unsigned app_frame=0;app_frame<4;++app_frame) {
        const auto target=170+30*app_frame;
        const auto waits=trace.waits, ends=trace.ends;
        check(submission.displayTime==target,"The app begins at the announced native display time");
        auto queued=std::async(std::launch::async,[&] { return presenter->wait_frame(&wait_info,&state); });
        const bool returned=queued.wait_for(std::chrono::seconds(1))==std::future_status::ready;
        if (!returned) presenter->end_session();
        check(queued.get()==XR_SUCCESS && returned && trace.waits==waits &&
            state.predictedDisplayTime==target+30 && state.predictedDisplayPeriod==30,
            "A pipelined app wait returns before EndFrame without claiming a runtime slot");
        check(submit(formats)==XR_SUCCESS && trace.waits==waits+3 && trace.ends==ends+3 &&
            trace.times[ends]==target-20 && trace.times[ends+1]==target-10 &&
            trace.times[ends+2]==target && trace.depth[ends]==nullptr && trace.depth[ends+2]==&depth,
            "Vulkan FG inserts both earlier frames and reserves the next real wait after native submission");
        check(presenter->begin_frame(&begin_info)==XR_SUCCESS && trace.waits==waits+3,
            "The pipelined app begins its already reserved frame");
        submission.displayTime=state.predictedDisplayTime;
    }
    trace.permit_upload=false;
    check(submit(formats)==XR_SUCCESS && trace.submitted.back()==app_chain && !trace.began &&
        trace.times.back()==submission.displayTime,
        "An upload failure releases the images and submits the original stereo at its announced time");
    trace.permit_upload=true;
    for (unsigned i=0;i<2;++i) {
        wait_and_begin();
        check(state.predictedDisplayPeriod==10 && submit(formats)==XR_SUCCESS &&
            trace.times.back()==submission.displayTime,
            "Submit at native cadence while the runtime clock catches up");
    }
    wait_and_begin();
    check(state.predictedDisplayTime==320 && state.predictedDisplayPeriod==30,
        "The first eligible frame can reserve generated intervals again");
    const auto before=trace.times.size();
    trace.next_wait_step=25;
    check(submit(formats)==XR_SUCCESS && trace.times.size()==before+2 &&
        trace.times[before]<submission.displayTime && trace.times.back()==submission.displayTime &&
        trace.depth[before]==nullptr && trace.depth.back()==&depth,
        "Drop the generated phase that collides with the native target and submit the native image at its announced time");
    wait_and_begin();
    check(submit({})==XR_SUCCESS && trace.submitted.back()==app_chain,
        "An unsupported Vulkan format passes through");
    const auto status=presenter->status();
    check(status.compatible_session && status.generated_frames==11 && status.fallback_frames>=2,
        "The Vulkan presenter reports native fallbacks and actual generated submissions");
    // Turning FG off must still bridge an app wait already returned while FG was on.
    wait_and_begin();
    const auto waits=trace.waits;
    check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS && trace.waits==waits,
        "Wait for the next frame before disabling FG");
    presenter->configure(false,true);
    check(submit(formats)==XR_SUCCESS && trace.waits==waits+1 &&
        presenter->begin_frame(&begin_info)==XR_SUCCESS,
        "Disabling FG drains the queued app wait and leaves its BeginFrame paired");
    submission.displayTime=state.predictedDisplayTime;
    check(submit(formats)==XR_SUCCESS && trace.times.back()==state.predictedDisplayTime,
        "The first native frame after disabling FG keeps its predicted time");
    presenter->configure(true,false,3);
    wait_and_begin();
    const auto before_discard = trace.waits;
    check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS && trace.waits==before_discard,
        "Get a deferred wait for the next frame before discarding the current one");
    check(presenter->begin_frame(&begin_info)==XR_FRAME_DISCARDED && trace.waits==before_discard+1,
        "BeginFrame can discard the current frame and reserve the deferred runtime slot");
    submission.displayTime=state.predictedDisplayTime;
    check(submit(formats)==XR_SUCCESS && trace.times.back()==state.predictedDisplayTime,
        "A frame following a discard submits at the app's announced time");
    presenter->close();
    check(trace.destroys==2,"Vulkan presenter retires owned swapchains before session teardown");
    std::cout<<"PASS Vulkan OpenXR cadence, auxiliary layers, native depth, generated poses, pipelined waits and fallback\n";
}
}
