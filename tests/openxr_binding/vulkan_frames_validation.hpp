#pragma once

#include <functional>

namespace vulkan_frames_fixture {
struct Trace {
    unsigned waits{}, begins{}, ends{}, releases{}, destroys{}, resets{}, captures{};
    unsigned app_pending{}, generated_requested{};
    bool neural_requested{}, permit_upload{true}, render{true}, began{};
    XrTime time{100};
    XrDuration next_wait_step{10};
    std::function<void()> on_begin;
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
    check(trace.app_pending && !trace.began,"Vulkan FG begins exactly one waited frame");
    --trace.app_pending;trace.began=true;++trace.begins;
    if (const auto on_begin=std::exchange(trace.on_begin,{})) on_begin();
    return XR_SUCCESS;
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
    check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS &&
        state.predictedDisplayTime==submission.displayTime+1 && state.predictedDisplayPeriod==10,
        "A pipelined wait keeps the native cadence and its predicted time remains monotonic");
    check(submit(formats)==XR_SUCCESS && trace.generated_requested==1 && trace.phases.back()==0 &&
        trace.times.back()==submission.displayTime,
        "Pipelined wait owns its runtime slot and the current native image keeps its announced time");
    check(std::string_view(presenter->diagnostic_text()).find("pipelined OpenXR wait")!=std::string_view::npos,
        "A native fallback reports pipelined timing when the app already owns the next wait");
    check(presenter->begin_frame(&begin_info)==XR_SUCCESS,"The pipelined app can begin its frame");
    submission.displayTime=state.predictedDisplayTime;
    trace.permit_upload=false;
    check(submit(formats)==XR_SUCCESS && trace.submitted.back()==app_chain && !trace.began,
        "An upload failure releases both images and submits the original stereo layer");
    trace.permit_upload=true;
    trace.on_begin=[&] {
        check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS,"Next app wait can finish during downstream BeginFrame");
    };
    check(presenter->wait_frame(&wait_info,&state)==XR_SUCCESS,"Wait for an overlapping native frame");
    submission.displayTime=state.predictedDisplayTime;
    check(presenter->begin_frame(&begin_info)==XR_SUCCESS,"Begin whose runtime wakes the next wait");
    check(submit(formats)==XR_SUCCESS && trace.times.back()==submission.displayTime &&
        trace.generated_requested==1 && trace.phases.back()==0,
        "Concurrent wait keeps its own timing, and the current native frame keeps its target");
    submission.displayTime=state.predictedDisplayTime;
    check(presenter->begin_frame(&begin_info)==XR_SUCCESS,"Begin the app frame woken by the previous BeginFrame");
    check(submit(formats)==XR_SUCCESS && trace.times.back()==submission.displayTime &&
        trace.generated_requested==1,"Submit at native cadence while the runtime clock catches up");
    wait_and_begin();
    check(state.predictedDisplayTime==210 && state.predictedDisplayPeriod==30,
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
    check(status.compatible_session && status.generated_frames==3 && status.fallback_frames>=2,
        "The Vulkan presenter reports native fallbacks and actual generated submissions");
    presenter->close();
    check(trace.destroys==2,"Vulkan presenter retires owned swapchains before session teardown");
    std::cout<<"PASS Vulkan OpenXR cadence, auxiliary layers, native depth, generated poses, pipelined waits and fallback\n";
}
}
