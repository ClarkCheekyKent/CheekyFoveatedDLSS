#include "vulkan_calibration.hpp"
#include "eye_calibration.hpp"
#include "eye_calibration_pixels.hpp"
#include "gaze_foveation.hpp"
#include <d3d11.h>
#include <wrl/client.h>
#include "vulkan_api.hpp"
#include "vulkan_gpu.hpp"
#include "vulkan_observer.hpp"
#include "vulkan_backend.hpp"
#include "vulkan_nr_runtime.hpp"
#include "vulkan_nr.hpp"
#include "../shared/vulkan_xr_frame_api.hpp"
#include <filesystem>
#include "ngx_frame_contract.hpp"
#include "mock_ngx_parameters.hpp"
#include <cstdio>
#include <stdexcept>
#include <vector>
#include <cmath>
#include <array>

using namespace cheeky::foveated_dlss;
namespace cheeky::foveated_dlss {
HMODULE find_loaded_ngx_core_runtime() noexcept {return GetModuleHandleW(L"_nvngx.dll");}
}
extern "C" PFN_vkVoidFunction VKAPI_CALL CheekyVkGetDeviceProcAddr(VkDevice,const char*);
extern "C" bool CheekyVulkanXR_GetFramesV1(CheekyVulkanXrFramesV1*) noexcept;
namespace {
void require(bool ok,const char* message){if(!ok){std::fprintf(stderr,"Vulkan check failed: %s\n",message);throw std::runtime_error(message);}}
VulkanDeviceApi api;
unsigned creations{},releases{},evaluations{};
struct FakeFeature {unsigned type{},quality{};};
unsigned nr_evaluations{},peripheral_evaluations{};
std::array<const NgxHandle*,max_nr_passes> nr_handles{};
std::array<unsigned,max_nr_passes> nr_styles{};
unsigned nr_attempted{},fail_nr_pass{};
unsigned rr_center_calls{},rr_periphery_calls{},rr_game_calls{};
bool fail_rr_periphery{};
struct RrLayoutAudit {
    VulkanDeviceApi& device;
    PFN_vkCmdPipelineBarrier next;
    VkImage color,guide;
    VkImageLayout color_layout{},guide_layout{};

    static RrLayoutAudit* active;
    static VKAPI_ATTR void VKAPI_CALL barrier(VkCommandBuffer command,VkPipelineStageFlags src,VkPipelineStageFlags dst,
        VkDependencyFlags flags,unsigned memory_count,const VkMemoryBarrier* memory,
        unsigned buffer_count,const VkBufferMemoryBarrier* buffers,unsigned image_count,const VkImageMemoryBarrier* images) {
        for(unsigned i=0;i<image_count;++i) {
            if(images[i].image==active->color)active->color_layout=images[i].newLayout;
            if(images[i].image==active->guide)active->guide_layout=images[i].newLayout;
        }
        active->next(command,src,dst,flags,memory_count,memory,buffer_count,buffers,image_count,images);
    }
    RrLayoutAudit(VulkanDeviceApi& a,VkImage color_image,VkImage guide_image)
        :device(a),next(a.CmdPipelineBarrier),color(color_image),guide(guide_image) {
        active=this;
        device.CmdPipelineBarrier=barrier;
    }
    ~RrLayoutAudit(){device.CmdPipelineBarrier=next;active=nullptr;}
};
RrLayoutAudit* RrLayoutAudit::active{};
void* previous_nr_output{};
VulkanNgxResource* original_motion{};
VkBuffer motion_readback{};
VkDeviceSize motion_readback_offset{};
bool inspect_motion{},expect_converted_motion{};
bool expect_packed_creation{};
int expected_history_reset{-1};
template<class T> T load(const char* name){return reinterpret_cast<T>(api.gdpa(api.device,name));}
void test_vulkan_xr_frame_gpu(VkCommandBuffer command,VkQueue queue,unsigned family) {
    constexpr unsigned side=64;
    constexpr VkFormat format=VK_FORMAT_R8G8B8A8_UNORM;
    std::array<VulkanImage,2> inputs,outputs;
    VulkanBuffer public_pixels;
    for (unsigned eye=0;eye<2;++eye) {
        require(inputs[eye].create(api,side,side,format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),"allocate fake XR input");
        require(outputs[eye].create(api,side,side,format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),"allocate fake XR output");
    }
    require(public_pixels.create(api,2*side*side*4,VK_BUFFER_USAGE_TRANSFER_DST_BIT),"allocate XR pixel readback");
    const auto observed=CheekyVkGetDeviceProcAddr;
    const auto begin=reinterpret_cast<PFN_vkBeginCommandBuffer>(observed(api.device,"vkBeginCommandBuffer"));
    const auto reset=reinterpret_cast<PFN_vkResetCommandBuffer>(observed(api.device,"vkResetCommandBuffer"));
    const auto submit=reinterpret_cast<PFN_vkQueueSubmit>(observed(api.device,"vkQueueSubmit"));
    const auto record=[&] {
        require(reset(command,0)==VK_SUCCESS,"reset fake XR command");
        const VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,nullptr,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        require(begin(command,&info)==VK_SUCCESS,"begin fake XR command");
    };
    const auto complete=[&] {
        require(load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(command)==VK_SUCCESS,"end fake XR command");
        VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};info.commandBufferCount=1;info.pCommandBuffers=&command;
        require(submit(queue,1,&info,VK_NULL_HANDLE)==VK_SUCCESS &&
            load<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue)==VK_SUCCESS,"finish fake XR command");
    };
    const auto clear_image=[&](VulkanImage& image,const VkClearColorValue& color,VkImageLayout old) {
        auto& resource=image.ngx.resource.image;
        vulkan_barrier(api,command,resource,old,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
        load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(command,resource.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&color,1,&resource.range);
        vulkan_barrier(api,command,resource,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    };
    CheekyVulkanXrFramesV1 fns;
    require(CheekyVulkanXR_GetFramesV1(&fns),"resolve Vulkan headset frame ABI");
    const CheekyVulkanMenuBinding binding{nullptr,api.instance,api.physical,api.device,family,0,nullptr};
    const auto frames=fns.create(&binding);
    require(frames!=nullptr,"create native Vulkan headset frame backend");
    Settings settings;
    settings.fg.enabled=true;settings.fg.multiplier=2;
    settings.fg.foveated=true;
    settings.fg.center_method=cheeky_fg_dlss;
    settings.fg.peripheral_method=cheeky_fg_optical_fast_depth;
    update_settings(settings);
    const CheekyVulkanXrEye eyes[]{{1,0,{{0,0},{side,side}}},{2,0,{{0,0},{side,side}}}};
    const auto color_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    for (unsigned frame=1;frame<=3;++frame) {
        record();
        const float value=frame==1?.125F:frame==2?.25F:.75F;
        clear_image(inputs[0],VkClearColorValue{{value,0,0,1}},frame==1?VK_IMAGE_LAYOUT_UNDEFINED:color_layout);
        clear_image(inputs[1],VkClearColorValue{{0,value,0,1}},frame==1?VK_IMAGE_LAYOUT_UNDEFINED:color_layout);
        if (frame==1) for (auto& output:outputs) clear_image(output,VkClearColorValue{{0,0,1,1}},VK_IMAGE_LAYOUT_UNDEFINED);
        complete();
        for (unsigned eye=0;eye<2;++eye) {
            const CheekyVulkanXrSource source{eye+1,inputs[eye].ngx.resource.image.image,format,{side,side},1};
            require(fns.capture(frames,&source,frame),"capture Vulkan eye in color attachment layout");
        }
        const unsigned phases = frame==3 ? 1 : 0;
        const auto output=fns.prepare(frames,eyes,frame,phases,false);
        require(output.generated==phases && !output.neural,"keep history across a native-only Vulkan interval");
    }
    const CheekyVulkanXrOutput targets[]{{outputs[0].ngx.resource.image.image,format,{side,side}},
        {outputs[1].ngx.resource.image.image,format,{side,side}}};
    require(fns.upload(frames,targets,1),"upload generated Vulkan stereo to color targets");
    record();
    for(unsigned eye=0;eye<2;++eye) {
        const auto& resource=outputs[eye].ngx.resource.image;
        vulkan_barrier(api,command,resource,color_layout,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.bufferOffset=eye*side*side*4;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.imageExtent={side,side,1};
        load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(command,resource.image,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,public_pixels.buffer,1,&copy);
    }
    complete();
    const auto* pixels=static_cast<const std::uint8_t*>(public_pixels.mapped);
    for (unsigned eye=0;eye<2;++eye) for (unsigned pixel=0;pixel<side*side;++pixel) {
        const auto* color=pixels+(eye*side*side+pixel)*4;
        require(std::abs(int(color[eye])-128)<=1 && color[1-eye]==0 && color[2]==0 && color[3]==255,
            "Vulkan FG falls back to Optiflow with the most recent native images for both eyes");
    }
    require(!fns.prepare(frames,eyes,4,1,false).generated,"missing fresh copies invalidate the Vulkan stereo pair");
    fns.destroy(frames);

    // Exercise the real Vulkan guide and codec dispatches with a stand-in for
    // the NVIDIA model. Headset optical flow and flat depth use smaller grids
    // than the eye image, unlike the game's usual DLSS guide textures.
    VulkanImage color,flow,depth;
    require(color.create(api,side,side,VK_FORMAT_R16G16B16A16_SFLOAT) &&
        flow.create(api,8,8,VK_FORMAT_R32G32_SFLOAT) && depth.create(api,1,1,VK_FORMAT_R32_SFLOAT),
        "allocate headset NR inputs");
    VulkanNrPipelines pipelines;
    VulkanNrSlot slot;
    VulkanNrHistory history;
    VulkanNgxCallbacks model;
    model.create=[](VkCommandBuffer,unsigned feature,NgxParameters*,NgxHandle** handle) -> NgxResult {
        require(feature==18,"use Vulkan DLSS-NR feature for headset mode");
        static unsigned fake_feature;
        *handle=reinterpret_cast<NgxHandle*>(&fake_feature);
        return 1;
    };
    model.evaluate=[](VkCommandBuffer cmd,const NgxHandle*,const NgxParameters* params,NgxProgressCallback) -> NgxResult {
        void* output{};
        require(ngx_succeeded(params->Get("DLSSNR.Output",&output)),"submit a Vulkan headset model output");
        const auto& image=static_cast<VulkanNgxResource*>(output)->resource.image;
        const VkClearColorValue green{{0,1,0,1}};
        load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(cmd,image.image,VK_IMAGE_LAYOUT_GENERAL,&green,1,&image.range);
        return 1;
    };
    model.release=[](NgxHandle*) -> NgxResult {return 1;};
    record();
    for (auto* image : {&color,&flow,&depth}) {
        vulkan_prepare_image(api,command,*image);
        const VkClearColorValue value{{image==&flow?.125F:.5F,-.0625F,0,1}};
        auto& resource=image->ngx.resource.image;
        load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(command,resource.image,VK_IMAGE_LAYOUT_GENERAL,&value,1,&resource.range);
        vulkan_barrier(api,command,resource,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL);
    }
    settings.nr_enabled=true;settings.nr_foveated=false;settings.nr_processing_order=NrProcessingOrder::universal;
    DlssFrameContract contract;
    contract.output_width=contract.output_height=contract.render_width=contract.render_height=side;
    contract.motion_vector_scale_x=contract.motion_vector_scale_y=side;
    NgxResult inference{};
    require(vulkan_nr(api,command,contract,settings,nullptr,nullptr,color.ngx,depth.ngx,flow.ngx,pipelines,slot,history,model,inference),
        "evaluate Universal DLSS 5 through the Vulkan model and codec path");
    const VulkanImage* read_images[]{&slot.motion,&slot.depth,&color};
    for (unsigned i=0;i<3;++i) {
        const auto& resource=read_images[i]->ngx.resource.image;
        vulkan_barrier(api,command,resource,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.bufferOffset=i*16;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.imageOffset={side-1,side-1,0};copy.imageExtent={1,1,1};
        load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(command,resource.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            public_pixels.buffer,1,&copy);
    }
    complete();
    const auto* guides=static_cast<const float*>(public_pixels.mapped);
    require(std::abs(guides[0]-.125F)<.0001F && std::abs(guides[1]+.0625F)<.0001F &&
        std::abs(guides[4]-.5F)<.0001F,"small optical and flat depth guides cover the entire headset eye");
    const auto* green=reinterpret_cast<const std::uint16_t*>(static_cast<const std::byte*>(public_pixels.mapped)+32);
    require(green[0]==0 && green[1]==0x3c00 && green[2]==0 && green[3]==0x3c00,
        "Vulkan Universal DLSS 5 decodes the model into the submitted eye color");
    history={};
    slot.destroy(api);pipelines.destroy(api);
    for (auto* image:{&color,&flow,&depth}) image->destroy(api);
    public_pixels.destroy(api);
    for (auto& input:inputs) input.destroy(api);
    for (auto& output:outputs) output.destroy(api);
    std::puts("PASS native Vulkan headset capture, interpolation, upload, stale frame rejection and Universal NR guides and color");
}
NgxResult create(VkCommandBuffer,unsigned feature,NgxParameters* p,NgxHandle** out) {
    require((feature==1 || feature==13 || feature==18) && get_ui(p,"Width") && get_ui(p,"OutWidth"),"private create contract");
    if (feature == 1 && get_ui(p,"PerfQualityValue") != 5U && expect_packed_creation) {
        void* motion{};
        require(ngx_succeeded(p->Get("MotionVectors",&motion)) && motion && motion!=original_motion,
            "private creation must receive the packed motion texture");
        require(!get_ui(p,"DLSS.Input.MV.Subrect.Base.X") && !get_ui(p,"DLSS.Input.MV.Subrect.Base.Y"),
            "packed motion must start at zero during private creation");
    }
    ++creations;*out=reinterpret_cast<NgxHandle*>(new FakeFeature{feature,get_ui(p,"PerfQualityValue")});return 1;
}
NgxResult release(NgxHandle* handle){delete reinterpret_cast<FakeFeature*>(handle);++releases;return 1;}
NgxResult evaluate(VkCommandBuffer cmd,const NgxHandle* handle,const NgxParameters* p,NgxProgressCallback) {
    const auto feature=*reinterpret_cast<const FakeFeature*>(handle);
    void* value{};require(ngx_succeeded(p->Get(feature.type==18?"DLSSNR.Output":"Output",&value)),"private output binding");
    const auto& image=static_cast<VulkanNgxResource*>(value)->resource.image;
    require(image.width==get_ui(p,"OutWidth") && image.height==get_ui(p,"OutHeight"),"private output extent");
    const bool nr=feature.type==18,peripheral=feature.quality==5;
    if(nr) {
        void* input{};
        require(ngx_succeeded(p->Get("DLSSNR.Color",&input)) && input && input!=value,"NR must use distinct input and output images");
        require(nr_attempted<nr_handles.size(),"unexpected additional NR pass");
        if(nr_attempted)require(input==previous_nr_output,"an NR pass must read its predecessor's output");
        for(unsigned pass=0;pass<nr_attempted;++pass)
            require(nr_handles[pass]!=handle,"each NR pass must have an independent history handle");
        nr_handles[nr_attempted]=handle;
        nr_styles[nr_attempted]=get_ui(p,"DLSSNR.Style");
        previous_nr_output=value;
        if(++nr_attempted==fail_nr_pass)return 0xBAD00001U;
    }
    if(expected_history_reset>=0 && !nr && !peripheral)
        require(get_ui(p,"Reset")==static_cast<unsigned>(expected_history_reset),"private history must reset after a bypass and stay warm on consecutive frames");
    if(inspect_motion && !nr && !peripheral) {
        void* mv{};require(ngx_succeeded(p->Get("MotionVectors",&mv)),"motion binding");
        require((mv!=original_motion)==expect_converted_motion,"unexpected original or zero-origin motion binding");
        const auto x=get_ui(p,"DLSS.Input.MV.Subrect.Base.X"),y=get_ui(p,"DLSS.Input.MV.Subrect.Base.Y");
        require(x==(expect_converted_motion?0U:get_ui(p,"DLSS.Input.Color.Subrect.Base.X")) &&
            y==(expect_converted_motion?0U:get_ui(p,"DLSS.Input.Depth.Subrect.Base.Y")),"motion crop coordinates");
        const auto& source=static_cast<VulkanNgxResource*>(mv)->resource.image;
        vulkan_barrier(api,cmd,source,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};copy.bufferOffset=motion_readback_offset;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.imageOffset={static_cast<int>(x),static_cast<int>(y),0};copy.imageExtent={1,1,1};
        load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cmd,source.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,motion_readback,1,&copy);
        vulkan_barrier(api,cmd,source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
    }
    if(feature.type==13) {
        const unsigned x=get_ui(p,"DLSS.Input.DiffuseAlbedo.Subrect.Base.X");
        void* matrix{};
        require(ngx_succeeded(p->Get("ViewToClipMatrix",&matrix)) && matrix,"Vulkan RR projection parameter");
        if(feature.quality==5) {
            require(x==0 && *static_cast<const float*>(matrix)==1.F,"peripheral RR must retain the full guide and projection");
            ++rr_periphery_calls;
            if(fail_rr_periphery)return 0xBAD00001U;
        }else if(feature.quality==1 && x==0) {
            const auto* audit=RrLayoutAudit::active;
            require(audit && audit->color_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                audit->guide_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                "native RR fallback must see the original color and guide layouts");
            require(get_ui(p,"Reset")==static_cast<unsigned>(rr_game_calls!=1U),
                "the first native RR frame after private rendering must reset history exactly once");
            ++rr_game_calls;
        }else {
            require(x>0 && *static_cast<const float*>(matrix)>1.F,"center RR must crop its guide and projection together");
            ++rr_center_calls;
        }
    }
    const VkClearColorValue color{{nr||peripheral?1.0F:0, nr?0.0F:1,0,1}};
    load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(cmd,image.image,VK_IMAGE_LAYOUT_GENERAL,&color,1,&image.range);
    if(nr)++nr_evaluations;else {++evaluations;if(peripheral)++peripheral_evaluations;}return 1;
}
void calibration_test(VkCommandBuffer cmd,VkQueue queue,PFN_vkGetDeviceProcAddr observed,
    VkFormat format,bool mono,bool cropped) {
    using Microsoft::WRL::ComPtr;
    constexpr unsigned size=512;
    const unsigned submitted_size=cropped?384:size,offset=cropped?64:0;
    const auto saved=configured_settings();
    auto settings=saved;settings.eye_calibration_method=cropped?EyeCalibrationMethod::full:EyeCalibrationMethod::standard;
    settings.eye_calibration_continuous=!cropped;
    settings.eye_marker_calibration=false;
    settings.manual_stereo_mapping=false;
    settings.center_mode=FoveationCenterMode::openxr_gaze;
    update_settings(settings);
    set_eye_calibration_learning(0,0,0);
    eye_calibration_stop();eye_calibration_reset_stats();eye_calibration_enable(!cropped,cropped);
    register_stereo_view(8901);if (!mono) register_stereo_view(8902);
    ComPtr<ID3D11Device> device11;ComPtr<ID3D11DeviceContext> context11;
    require(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
        &device11,nullptr,&context11)),"calibration submission device");
    std::array<ComPtr<ID3D11Texture2D>,2> submitted;
    D3D11_TEXTURE2D_DESC td{};td.Width=td.Height=submitted_size;td.MipLevels=td.ArraySize=1;
    td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;
    for (auto& texture:submitted) require(SUCCEEDED(device11->CreateTexture2D(&td,nullptr,&texture)),"submission texture");
    VulkanImage source;require(source.create(api,size,size,format),"calibration source");
    const auto dxformat=format==VK_FORMAT_R16G16B16A16_SFLOAT?DXGI_FORMAT_R16G16B16A16_FLOAT:
        format==VK_FORMAT_R8G8B8A8_UNORM?DXGI_FORMAT_R8G8B8A8_UNORM:DXGI_FORMAT_R32G32B32A32_FLOAT;
    const unsigned bytes=calibration_pixel_bytes(dxformat);
    VulkanBuffer readback;require(readback.create(api,size*size*bytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT),"calibration transfer");
    MockNgxParameters parameters;parameters.Set("Output",static_cast<void*>(&source.ngx));
    DlssFrameContract contract{};contract.output_width=contract.output_height=size;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version=CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size=sizeof(snapshot);
    snapshot.view_count=2;
    snapshot.status_flags=CHEEKY_GAZE_STATUS_LAYER_ACTIVE|CHEEKY_GAZE_STATUS_MAPPING_READY;
    for(unsigned eye=0;eye<2;++eye) {
        auto& v=snapshot.views[eye];
        v.flags=CHEEKY_GAZE_VIEW_RESOURCE_VALID|CHEEKY_GAZE_VIEW_SUBMITTED_PROJECTION;
        v.resource_identity=reinterpret_cast<std::uintptr_t>(submitted[eye].Get());
        v.image_rect_width=v.image_rect_height=submitted_size;
    }
    const auto observe=[&](unsigned width,unsigned height) {
        CropGeometry crop{};
        bool reset{};
        require(calculate_coordinated_crop(settings,8901,nullptr,width,height,width,height,0,0,crop,reset,
            &snapshot,nullptr,reinterpret_cast<std::uintptr_t>(source.ngx.resource.image.image)),"observe the Vulkan DLSS rectangle");
    };
    const auto advance=[&](unsigned width,unsigned height) {
        ++snapshot.predicted_display_time;
        observe(width,height);
    };
    if(cropped) {
        snapshot.session_generation=8899;
        eye_calibration_frame(EyeCalibrationBackend::openxr,8899,12);
        for(unsigned frame=0;frame<5;++frame) advance(size,size);
        require(!eye_calibration_enabled() && !eye_calibration_stats().consensus_unavailable,
            "Unsupported Vulkan to D3D12 marker capture must keep Consensus");
        snapshot.session_generation=8900;
        eye_calibration_frame(EyeCalibrationBackend::openxr,8900,11);
        for(unsigned frame=0;frame<6;++frame) {
            advance(size,size);
            observe(submitted_size,submitted_size);
        }
        require(!eye_calibration_enabled() && eye_identity_vote_allowed(),
            "A viable eye-sized DLSS evaluation in the same interval keeps Consensus");
        advance(size,size);
        for(unsigned eval=0;eval<8;++eval) observe(size,size);
        require(!eye_calibration_enabled(),"Multiple DLSS calls on one submission do not start markers");
        for(unsigned frame=0;frame<3;++frame) advance(size,size);
        require(eye_calibration_enabled() && eye_calibration_stats().consensus_unavailable && !eye_identity_vote_allowed() &&
            !configured_settings().eye_marker_calibration, "Incompatible eye rectangles select session-only Marker calibration");

        auto manual=settings;
        manual.manual_stereo_mapping=true;
        update_settings(manual);
        eye_calibration_enable(false,true);
        require(!eye_calibration_enabled() && eye_calibration_stats().consensus_unavailable,
            "Manual eye mapping still takes precedence");
        update_settings(settings);
        eye_calibration_enable(false,true);
        require(eye_calibration_enabled(),"Returning from Manual restores the automatic Marker fallback");
    }
    std::vector<CalibrationPixel> pixels(submitted_size*submitted_size);
    bool blank=true;
    const auto render=[&](unsigned candidate,bool execute=true) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        require(reinterpret_cast<PFN_vkBeginCommandBuffer>(observed(api.device,"vkBeginCommandBuffer"))(cmd,&begin)==VK_SUCCESS,"begin calibration");
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.image=source.ngx.resource.image.image;barrier.subresourceRange=source.ngx.resource.image.range;
        barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_GENERAL;
        barrier.dstAccessMask=VK_ACCESS_MEMORY_WRITE_BIT|VK_ACCESS_MEMORY_READ_BIT;
        barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        reinterpret_cast<PFN_vkCmdPipelineBarrier>(observed(api.device,"vkCmdPipelineBarrier"))(cmd,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&barrier);
        const VkClearColorValue gray{{.2F,.2F,.2F,1}};
        load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(cmd,barrier.image,VK_IMAGE_LAYOUT_GENERAL,&gray,1,&barrier.subresourceRange);
        contract.view_id=8901+candidate;
        vulkan_calibration_stamp(cmd,&parameters,contract);
        vulkan_barrier(api,cmd,source.ngx.resource.image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={size,size,1};
        load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cmd,barrier.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.buffer,1,&copy);
        require(load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd)==VK_SUCCESS,"end calibration");
        if (execute) {
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&cmd;
            require(reinterpret_cast<PFN_vkQueueSubmit>(observed(api.device,"vkQueueSubmit"))(queue,1,&submit,VK_NULL_HANDLE)==VK_SUCCESS,"submit calibration");
            require(load<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue)==VK_SUCCESS,"calibration transfer completion");
        }
        require(reinterpret_cast<PFN_vkResetCommandBuffer>(observed(api.device,"vkResetCommandBuffer"))(cmd,0)==VK_SUCCESS,"retire calibration recording");
        if (!execute) return;
        const auto* data=static_cast<const unsigned char*>(readback.mapped);
        for (unsigned y=0;y<submitted_size;++y) for (unsigned x=0;x<submitted_size;++x)
            pixels[y*submitted_size+x]=blank?CalibrationPixel{.2F,.2F,.2F,1}:
                calibration_decode(data+((y+offset)*size+x+offset)*bytes,dxformat);
        context11->UpdateSubresource(submitted[mono?0:1-candidate].Get(),0,nullptr,pixels.data(),submitted_size*16,0);
        if (mono) context11->UpdateSubresource(submitted[1].Get(),0,nullptr,pixels.data(),submitted_size*16,0);
    };
    const auto tick=[&] {
        eye_calibration_frame(EyeCalibrationBackend::openxr,8900,11);
        render(0);if (!mono) render(1);
        for (unsigned eye=0;eye<2;++eye) eye_calibration_result(eye_calibration_submit(submitted[eye].Get(),eye,0,0,1,1,0,
            EyeCalibrationBackend::openxr,8900),0,eye);
        context11->Flush();eye_calibration_tick();Sleep(5);
    };
    for (unsigned n=0;n<12;++n) tick();
    require(!eye_calibration_stats().valid,"absent submitted markers must never map Vulkan eyes");
    blank=false;eye_calibration_recalibrate();
    for (unsigned n=0;n<180 && !eye_calibration_stats().valid;++n) tick();
    auto stats=eye_calibration_stats();
    if (!stats.valid) std::puts(eye_calibration_json().c_str());
    require(stats.valid && stats.source_graphics_api==13 && stats.submission_graphics_api==11,"Vulkan source must join D3D11 submissions");
    require(stats.left_view==(mono?8901:8902) && stats.right_view==8901,"physical eye mapping from Vulkan marker pixels");
    if (cropped) {
        require(stats.crop_mapping_active,"Vulkan locator grid must recover cropped submissions");
        const auto captures=eye_calibration_stats().captures;
        for (unsigned n=0;n<12;++n) tick();
        require(eye_calibration_stats().captures==captures,"retained Vulkan calibration stops capture");
        require(std::abs(pixels[20*submitted_size+20].r-.2F)<.01F,"retained source must remain unstamped");
    }
    // A recording which was reset without submission must not provide source proof.
    eye_calibration_recalibrate();
    eye_calibration_frame(EyeCalibrationBackend::openxr,8900,11);render(0,false);if (!mono) render(1,false);
    for (unsigned n=0;n<5;++n) eye_calibration_frame(EyeCalibrationBackend::openxr,8900,11);
    require(!stereo_eye_assignment(8901).calibrated,"unsubmitted recording cannot establish calibration");
    if(cropped) {
        for(unsigned frame=0;frame<4;++frame) advance(submitted_size,submitted_size);
        require(!eye_calibration_enabled() && !eye_calibration_stats().consensus_unavailable && eye_identity_vote_allowed(),
            "A compatible layout restores Consensus");
        for(unsigned frame=0;frame<4;++frame) advance(size,size);
        require(eye_calibration_enabled(),"Marker fallback can arm again after a layout change");
        eye_calibration_destroy_session(8900);
        require(!eye_calibration_enabled() && !eye_calibration_stats().consensus_unavailable,
            "Session end clears the automatic Marker fallback");
        std::puts("PASS Vulkan to D3D11 Marker fallback, crop recovery, and return to Consensus");
    }
    eye_calibration_stop();vulkan_calibration_forget_command(cmd);
    source.destroy(api);readback.destroy(api);
    unregister_stereo_view(8901);if (!mono) unregister_stereo_view(8902);update_settings(saved);
    std::printf("PASS Vulkan calibration format=%u mono=%u crop=%u: GPU source proof, missing markers, eye mapping, retirement\n",format,mono,cropped);
}

}
int run_vulkan_tests(bool real, bool integration) {
    SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
    std::setvbuf(stdout,nullptr,_IONBF,0);
    const bool real_rr=real && GetEnvironmentVariableW(L"CHEEKY_VULKAN_TEST_RR",nullptr,0)>0;
    const unsigned input_size=real_rr?1024U:real?512U:64U,output_size=real?input_size:128U;
    try {
        std::puts(real?"Starting real NVIDIA Vulkan model test":"Starting native Vulkan pixel tests");
        wchar_t bootstrap_path[32768]{};
        if(GetEnvironmentVariableW(L"CHEEKY_VULKAN_TEST_BOOTSTRAP",bootstrap_path,32768))
            require(LoadLibraryW(bootstrap_path)!=nullptr,"load drop-in bootstrap");
        HMODULE core{};std::filesystem::path model_directory;
        if(real) {
            wchar_t path[32768]{};
            require(GetEnvironmentVariableW(L"CHEEKY_VULKAN_TEST_CORE",path,32768)>0,"Set CHEEKY_VULKAN_TEST_CORE to NVIDIA's core DLL");
            core=LoadLibraryExW(path,nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);require(core!=nullptr,"load core");
            require(GetEnvironmentVariableW(L"CHEEKY_VULKAN_TEST_SR",path,32768)>0,"Set CHEEKY_VULKAN_TEST_SR to NVIDIA's SR DLL");
            model_directory=std::filesystem::path(path).parent_path();
        }
        auto loader=LoadLibraryExW(L"vulkan-1.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);require(loader!=nullptr,"Vulkan loader unavailable");
        auto gi=reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader,"vkGetInstanceProcAddr"));
        auto create_instance=reinterpret_cast<PFN_vkCreateInstance>(gi(VK_NULL_HANDLE,"vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.pApplicationName="Cheeky Vulkan tests";app.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ii.pApplicationInfo=&app;
        std::vector<std::string> nr_instance_extensions;
        std::vector<const char*> instance_extensions;
        if(real) {
            vulkan_nr_extensions(nr_instance_extensions);
            for(const auto& name:nr_instance_extensions){instance_extensions.push_back(name.c_str());std::printf("NR instance extension %s\n",name.c_str());}
            ii.enabledExtensionCount=static_cast<unsigned>(instance_extensions.size());ii.ppEnabledExtensionNames=instance_extensions.data();
        }
        VkInstance instance{};require(create_instance(&ii,nullptr,&instance)==VK_SUCCESS,"vkCreateInstance");
        auto enumerate=reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gi(instance,"vkEnumeratePhysicalDevices"));
        unsigned count{};require(enumerate(instance,&count,nullptr)==VK_SUCCESS && count,"No Vulkan GPU");
        std::vector<VkPhysicalDevice> physicals(count);enumerate(instance,&count,physicals.data());auto physical=physicals[0];
        auto families=reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gi(instance,"vkGetPhysicalDeviceQueueFamilyProperties"));
        families(physical,&count,nullptr);std::vector<VkQueueFamilyProperties> props(count);families(physical,&count,props.data());
        unsigned family{};while(family<count && !(props[family].queueFlags&VK_QUEUE_COMPUTE_BIT))++family;require(family<count,"No compute queue");
        float priority=1;VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qi.queueFamilyIndex=family;qi.queueCount=1;qi.pQueuePriorities=&priority;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};di.queueCreateInfoCount=1;di.pQueueCreateInfos=&qi;
        std::vector<std::string> nr_device_extensions;
        std::vector<const char*> device_extensions;
        if(real) {
            vulkan_nr_extensions(nr_device_extensions,instance,physical);
            for(const auto& name:nr_device_extensions){device_extensions.push_back(name.c_str());std::printf("NR device extension %s\n",name.c_str());}
            di.enabledExtensionCount=static_cast<unsigned>(device_extensions.size());di.ppEnabledExtensionNames=device_extensions.data();
        }
        VkDevice device{};require(reinterpret_cast<PFN_vkCreateDevice>(gi(instance,"vkCreateDevice"))(physical,&di,nullptr,&device)==VK_SUCCESS,"vkCreateDevice");
        auto gd=reinterpret_cast<PFN_vkGetDeviceProcAddr>(gi(instance,"vkGetDeviceProcAddr"));
        require(api.initialize(instance,physical,device,gi,gd) && (integration || vulkan_observe_device(instance,physical,device,gi,gd)),"Vulkan dispatch initialization");
        const auto observed=integration?gd:CheekyVkGetDeviceProcAddr;
        VkQueue queue{};reinterpret_cast<PFN_vkGetDeviceQueue>(observed(device,"vkGetDeviceQueue"))(device,family,0,&queue);
        VkCommandPool pool{};VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pci.queueFamilyIndex=family;pci.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        require(reinterpret_cast<PFN_vkCreateCommandPool>(observed(device,"vkCreateCommandPool"))(device,&pci,nullptr,&pool)==VK_SUCCESS,"command pool");
        VkCommandBuffer cmd{};VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};cai.commandPool=pool;cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;cai.commandBufferCount=1;
        require(reinterpret_cast<PFN_vkAllocateCommandBuffers>(observed(device,"vkAllocateCommandBuffers"))(device,&cai,&cmd)==VK_SUCCESS,"command buffer");
        if (!real) {
            test_vulkan_xr_frame_gpu(cmd,queue,family);
            require(reinterpret_cast<PFN_vkResetCommandBuffer>(observed(device,"vkResetCommandBuffer"))(cmd,0)==VK_SUCCESS,"retire Vulkan XR test recording");
        }
        VulkanNgxCallbacks real_sr{},real_nr{};
        if(real) {
            using Init=NgxResult(*)(unsigned long long,const wchar_t*,VkInstance,VkPhysicalDevice,VkDevice,PFN_vkGetInstanceProcAddr,PFN_vkGetDeviceProcAddr,unsigned,const NgxFeatureCommonInfo*);
            auto init=reinterpret_cast<Init>(GetProcAddress(core,"NVSDK_NGX_VULKAN_Init_Ext2"));require(init!=nullptr,"core Vulkan init export");
            const wchar_t* dirs[]={model_directory.c_str()};NgxFeatureCommonInfo common;common.path_list={dirs,1};
            const auto initialized=init(0x0876232cULL,L".",instance,physical,device,gi,gd,0x15,&common);
            std::printf("Real SR init 0x%08X\n",initialized);require(ngx_succeeded(initialized),"real SR initialization");
            real_sr.create=reinterpret_cast<VulkanNgxCreate>(GetProcAddress(core,"NVSDK_NGX_VULKAN_CreateFeature"));
            real_sr.evaluate=reinterpret_cast<VulkanNgxEvaluate>(GetProcAddress(core,"NVSDK_NGX_VULKAN_EvaluateFeature"));
            real_sr.release=reinterpret_cast<VulkanNgxRelease>(GetProcAddress(core,"NVSDK_NGX_VULKAN_ReleaseFeature"));
            require(real_sr.create && real_sr.evaluate && real_sr.release,"core Vulkan callbacks");
            NgxResult result{};const bool ready=integration || vulkan_nr_runtime(api,real_nr,result);
            std::printf("Real NR init 0x%08X ready=%u\n",result,ready);require(ready,"real NR initialization");
        }
        VulkanImage color,depth,motion,output;
        require(color.create(api,input_size,input_size,VK_FORMAT_R32G32B32A32_SFLOAT) && depth.create(api,input_size,input_size,VK_FORMAT_R32_SFLOAT) &&
            motion.create(api,input_size,input_size,VK_FORMAT_R32G32_SFLOAT) && output.create(api,output_size,output_size,VK_FORMAT_R32G32B32A32_SFLOAT),"test images");
        VkBuffer readback{};VkDeviceMemory memory{};
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=output_size*output_size*16+16;bi.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        require(api.CreateBuffer(device,&bi,nullptr,&readback)==VK_SUCCESS,"readback buffer");
        VkMemoryRequirements mr{};api.GetBufferMemoryRequirements(device,readback,&mr);
        unsigned type{};const auto flags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        while(type<api.memory.memoryTypeCount && (!(mr.memoryTypeBits&(1U<<type)) || (api.memory.memoryTypes[type].propertyFlags&flags)!=flags))++type;
        require(type<api.memory.memoryTypeCount,"readback memory type");
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ma.allocationSize=mr.size;ma.memoryTypeIndex=type;
        require(api.AllocateMemory(device,&ma,nullptr,&memory)==VK_SUCCESS && api.BindBufferMemory(device,readback,memory,0)==VK_SUCCESS,"readback memory");
        original_motion=&motion.ngx;motion_readback=readback;motion_readback_offset=output_size*output_size*16;
        MockNgxParameters p;p.Set("Width",input_size);p.Set("Height",input_size);p.Set("OutWidth",output_size);p.Set("OutHeight",output_size);
        p.Set("DLSS.Feature.Create.Flags",real?66U:2U);p.Set("PerfQualityValue",real?5U:1U);p.Set("MV.Scale.X",1.0F);p.Set("MV.Scale.Y",1.0F);
        p.Set("Color",static_cast<void*>(&color.ngx));p.Set("Depth",static_cast<void*>(&depth.ngx));p.Set("MotionVectors",static_cast<void*>(&motion.ngx));p.Set("Output",static_cast<void*>(&output.ngx));
        p.Set("Jitter.Offset.X",0.0F);p.Set("Jitter.Offset.Y",0.0F);p.Set("Pre.Exposure",1.0F);p.Set("Exposure.Scale",1.0F);
        const auto original=p.values;
        Settings settings;settings.auto_stereo_alignment=false;settings.peripheral_dlaa_enabled=false;settings.width=.5F;settings.height=.5F;
        settings.center_mode=FoveationCenterMode::fixed;
        settings.x_offset=settings.height_offset=0;settings.transition_width=0;settings.alignment_border_enabled=true;
        const VulkanNgxCallbacks callbacks=real?real_sr:VulkanNgxCallbacks{create,evaluate,release};
        const VulkanNgxCallbacks nr_callbacks=real?real_nr:callbacks;
        FakeFeature game_feature{1,1};
        NgxHandle* integrated_feature{};
        using HostCommand=bool(*)(const char*);
        using Snapshot=bool(*)(char*,unsigned);
        HMODULE host=GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll");
        HostCommand command{};Snapshot snapshot{};
        if(integration) {
            require(host!=nullptr,"Vulkan bootstrap did not load the host");
            command=reinterpret_cast<HostCommand>(GetProcAddress(host,"CheekyHost_Command"));
            snapshot=reinterpret_cast<Snapshot>(GetProcAddress(host,"CheekyHost_Snapshot"));
            require(command && snapshot,"host test exports");
            require(command("1\n1\nset\nEnabled=true\nNrEnabled=false\nPeripheralDlaa=false\nAutoStereoAlignment=false\nCenterMode=0\nWidth=0.5\nHeight=0.5\nAlignmentBorder=true\n"),"fixed SR settings");
        }
        for(unsigned frame=0;frame<(integration?6U:real?9U:10U);++frame) {
            std::printf("Vulkan frame %u recording\n",frame);
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            require(reinterpret_cast<PFN_vkBeginCommandBuffer>(observed(device,"vkBeginCommandBuffer"))(cmd,&begin)==VK_SUCCESS,"begin command");
            auto barrier=reinterpret_cast<PFN_vkCmdPipelineBarrier>(observed(device,"vkCmdPipelineBarrier"));
            for(auto* image:{&color,&depth,&motion,&output}) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.image=image->ngx.resource.image.image;b.subresourceRange=image->ngx.resource.image.range;
                b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_GENERAL;b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
                b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
                barrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
                const VkClearColorValue fill{{!real && image==&motion?4.0F:0.0F,!real && image==&motion?-2.0F:0.0F,image==&color?1.0F:0.0F,1}};
                load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(cmd,b.image,VK_IMAGE_LAYOUT_GENERAL,&fill,1,&b.subresourceRange);
            }
            DlssFrameContract contract{};require(read_ngx_frame_contract(&p,123,1,contract),"frame decode");
            if(frame==2)settings.width=.75F;
            if(!real)settings.height_offset=frame==3?.25F:0.0F;
            settings.fix_motion_blur=frame==5 || frame==6;
            inspect_motion=!real && frame<8;
            expect_converted_motion=frame==3 || frame==4 || settings.fix_motion_blur;
            expect_packed_creation=settings.fix_motion_blur;
            expected_history_reset=!real && frame>=5 && frame<=7?(frame==6?0:1):-1;
            if(frame==4){settings.peripheral_dlaa_enabled=true;settings.alignment_border_enabled=false;}
            if(frame==6){settings.peripheral_dlaa_enabled=false;settings.nr_enabled=true;settings.nr_width=settings.nr_height=.5F;settings.nr_transition_width=0;}
            if(frame==6) {
                settings.nr_passes=2;
                settings.nr_extra_passes[0].same_as_pass1=false;
                settings.nr_extra_passes[0].style=1;
                settings.nr_extra_passes[1].same_as_pass1=false;
                settings.nr_extra_passes[1].style=2;
            }
            if(frame==7){settings.nr_passes=3;settings.nr_processing_order=NrProcessingOrder::before_upscaling;}
            if(frame==8){settings.nr_passes=1;settings.enabled=real;settings.nr_processing_order=NrProcessingOrder::after_upscaling;}
            nr_attempted=0;previous_nr_output=nullptr;fail_nr_pass=0;
            if(frame==9){settings.nr_passes=3;fail_nr_pass=2;}
            NgxResult result{};
            if(integration) {
                if(!integrated_feature)require(ngx_succeeded(real_sr.create(cmd,1,&p,&integrated_feature)),"game Vulkan feature creation");
                if(frame==2)require(command("1\n2\nset\nWidth=0.75\n"),"resize fixed SR");
                if(frame==5)require(command("1\n3\nset\nCenterPreset=11\nFixMotionBlur=true\n"),"enable packed motion with preset K");
                result=real_sr.evaluate(cmd,integrated_feature,&p,nullptr);
                require(ngx_succeeded(result),"intercepted game evaluation");
                char status[32768]{};require(snapshot(status,sizeof(status)),"runtime snapshot");
                auto vk=std::string_view(status).substr(std::string_view(status).find("\"vulkan\""));
                const auto expected="\"active\":"+std::to_string(frame+1)+",";
                if(vk.find(expected)==vk.npos)std::puts(status);
                require(vk.find(expected)!=vk.npos,"native Vulkan SR hook did not process the frame");
            }else require(evaluate_vulkan_backend(cmd,&p,contract,settings,callbacks,result,real?nullptr:reinterpret_cast<NgxHandle*>(&game_feature),nullptr,&nr_callbacks),vulkan_backend_status().reason);
            if(!real && frame>=6) {
                const auto nr=vulkan_backend_status();
                require(nr_attempted==(frame==9?2U:settings.nr_passes),"unexpected number of Vulkan NR passes");
                require(nr.nr_running==(frame!=9),"a partial NR chain must be reported as inactive");
                require(nr_styles[0]==settings.nr_style,"first NR pass must retain its own tuning");
                if(nr_attempted>=2)require(nr_styles[1]==1,"second NR pass must use its own style");
                if(nr_attempted==3)require(nr_styles[2]==2,"third NR pass must use its own style");
            }
            require(p.values==original,"game parameter map changed");
            vulkan_barrier(api,cmd,output.ngx.resource.image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={output_size,output_size,1};
            load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cmd,output.ngx.resource.image.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback,1,&copy);
            require(load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd)==VK_SUCCESS,"end command");
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&cmd;
            require(reinterpret_cast<PFN_vkQueueSubmit>(observed(device,"vkQueueSubmit"))(queue,1,&submit,VK_NULL_HANDLE)==VK_SUCCESS,"submit");
            require(load<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue)==VK_SUCCESS,"wait for test readback");
            if(!integration && props[family].timestampValidBits && (frame==4 || frame==6)) {
                const auto sr=vulkan_gpu_timings()[static_cast<std::size_t>(VulkanGpuPass::foveated_sr)];
                require(sr.focus_ms>0 && sr.ms+1e-6>=sr.focus_ms+sr.periphery_ms,"focus and periphery must fit in the same SR call");
                if(frame==4) {
                    require(sr.periphery_ms>0,"peripheral DLAA must have its own GPU timestamp");
                    std::printf("PASS Vulkan SR split (ms): focus %.4f, periphery %.4f, total %.4f\n",sr.focus_ms,sr.periphery_ms,sr.ms);
                }else require(sr.periphery_ms==0,"a call without DLAA must clear the previous periphery timing");
            }
            if(!integration && (frame==6 || frame==7)) {
                const auto status=vulkan_backend_status();
                require(status.nr_running && status.nr_order==settings.nr_processing_order,
                    "Vulkan NR reports the processing order that ran");
            }
            float* pixels{};require(api.MapMemory(device,memory,0,bi.size,0,reinterpret_cast<void**>(&pixels))==VK_SUCCESS,"map readback");
            if(real) {
                unsigned finite{};double energy{};
                for(unsigned i=0;i<output_size*output_size*4;++i){finite+=std::isfinite(pixels[i]);energy+=std::abs(pixels[i]);}
                std::printf("Real frame %u result=0x%08X NR=0x%08X energy=%.3f active=%llu NRactive=%llu\n",frame,result,
                    vulkan_backend_status().nr_result,energy,vulkan_backend_status().active,vulkan_backend_status().nr_active);
                require(finite==output_size*output_size*4 && energy>output_size*output_size*.1,"real model pixels invalid");
                if(frame>=6)require(vulkan_backend_status().nr_active==frame-5,"real NR evaluation failed");
            }else {
            if(inspect_motion) {
                const auto* mv=pixels+output_size*output_size*4;
                require(std::abs(mv[0]-4.0F)<.001F && std::abs(mv[1]-(frame==3?2.0F:frame==4?-6.0F:-2.0F))<.001F,
                    "motion values changed for fixed crop or wrong moving-crop correction");
            }
            const auto center=(64*128+64)*4;
            if(frame==6 || frame==8)require(pixels[center]>.99F && pixels[center+1]<.01F,"post-SR NR output missing");
            else require(std::abs(pixels[center+1]-1)<.01F && pixels[center]<.01F,"center is not private DLSS output");
            if(frame==4 || frame==5)require(pixels[0]>.99F && pixels[1]>.99F,"peripheral DLAA output missing");
            else if(frame>=8)require(pixels[1]>.99F && pixels[0]<.01F,"NR-only path lost original game DLSS output");
            else require(std::abs(pixels[2]-1)<.01F && pixels[0]<.01F,"periphery is not source image");
            const unsigned border_x=frame<2?32:16;
            if(frame<4)require(pixels[(64*128+border_x)*4]>.99F,"alignment border missing");
            }
            api.UnmapMemory(device,memory);
        }
        if(!integration && props[family].timestampValidBits) {
            const auto gpu=vulkan_gpu_timings();
            const auto sample=[&](VulkanGpuPass pass) {return gpu[static_cast<std::size_t>(pass)];};
            const auto sr=sample(VulkanGpuPass::foveated_sr), game=sample(VulkanGpuPass::game_sr);
            const auto before=sample(VulkanGpuPass::nr_before), after=sample(VulkanGpuPass::nr_after);
            require(sr.ms>0 && before.ms>0 && after.ms>0,"expected GPU timestamps from completed Vulkan SR and NR work");
            require(before.workload.input_width==input_size && after.workload.output_width==output_size,
                "NR timings must carry the resolution of the measured call");
            if(!real) require(game.ms>0 && game.workload==sr.workload,"game and foveated SR timings must cover matching workloads");
            std::printf("PASS GPU timestamps (ms): game SR %.4f, foveated SR %.4f, NR before %.4f, NR after %.4f\n",
                game.ms,sr.ms,before.ms,after.ms);
        }
        if(!real)require(creations==14 && evaluations==12 && nr_evaluations==7 && peripheral_evaluations==2,"feature cache or pass count mismatch");
        expect_packed_creation=false;expected_history_reset=-1;
        if(!real) {
            // Worker threads can retain more command recordings than there are
            // queued frames. A single mono view must handle the whole rotation.
            std::array<VkCommandBuffer,16> rotation{};cai.commandBufferCount=static_cast<unsigned>(rotation.size());
            require(reinterpret_cast<PFN_vkAllocateCommandBuffers>(observed(device,"vkAllocateCommandBuffers"))(device,&cai,rotation.data())==VK_SUCCESS,"rotation command buffers");
            Settings fixed;fixed.auto_stereo_alignment=false;fixed.width=fixed.height=.5F;fixed.x_offset=fixed.height_offset=0;
            fixed.center_mode=FoveationCenterMode::fixed;
            fixed.peripheral_dlaa_enabled=false;fixed.nr_enabled=false;fixed.transition_width=0;fixed.alignment_border_enabled=true;
            inspect_motion=false;
            for(unsigned frame=0;frame<rotation.size()*2;++frame) {
                const auto recording=rotation[frame%rotation.size()];
                VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                require(reinterpret_cast<PFN_vkBeginCommandBuffer>(observed(device,"vkBeginCommandBuffer"))(recording,&begin)==VK_SUCCESS,"begin rotation command");
                vulkan_barrier(api,recording,output.ngx.resource.image,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
                DlssFrameContract contract{};require(read_ngx_frame_contract(&p,456,1,contract),"rotation frame contract");NgxResult result{};
                if(frame==16) {
                    auto missing=contract;missing.mv_base_x=UINT32_MAX;
                    require(!evaluate_vulkan_backend(recording,&p,missing,fixed,callbacks,result),"invalid motion region must bypass");
                }
                expected_history_reset=frame==0 || frame==16?1:0;
                const bool handled=evaluate_vulkan_backend(recording,&p,contract,fixed,callbacks,result);
                if(!handled)std::printf("Rotation frame %u: %s\n",frame,vulkan_backend_status().reason);
                require(handled,"mono command rotation bypassed Cheeky");
                if(frame==16) {
                    const auto status=vulkan_backend_status();
                    require(std::string_view(status.reason)=="Native Vulkan foveated DLSS active" &&
                        std::string_view(status.last_bypass_reason)=="Invalid Vulkan motion-vector crop",
                        "a successful Vulkan call must preserve the last bypass reason");
                }
                vulkan_barrier(api,recording,output.ngx.resource.image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={output_size,output_size,1};
                load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(recording,output.ngx.resource.image.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback,1,&copy);
                require(load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(recording)==VK_SUCCESS,"end rotation command");
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&recording;
                require(reinterpret_cast<PFN_vkQueueSubmit>(observed(device,"vkQueueSubmit"))(queue,1,&submit,VK_NULL_HANDLE)==VK_SUCCESS,"rotation submit");
                require(load<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue)==VK_SUCCESS,"rotation completion");
                float* pixels{};require(api.MapMemory(device,memory,0,bi.size,0,reinterpret_cast<void**>(&pixels))==VK_SUCCESS,"rotation readback");
                require(pixels[(64*128+32)*4]>.99F,"border disappeared during command-buffer rotation");api.UnmapMemory(device,memory);
            }
            expected_history_reset=-1;
            vulkan_release_view(456);
            reinterpret_cast<PFN_vkFreeCommandBuffers>(observed(device,"vkFreeCommandBuffers"))(device,pool,static_cast<unsigned>(rotation.size()),rotation.data());
            std::puts("PASS mono view: border present across 32 frames using 16 command buffers; history reset after bypass");
        }
        if(!integration) {
            // Exercise RR through the same recording observer and output as SR.
            if(!real || real_rr) {
                VulkanImage albedo,normals;
                require(albedo.create(api,input_size,input_size,VK_FORMAT_R32G32B32A32_SFLOAT) &&
                    normals.create(api,input_size,input_size,VK_FORMAT_R32G32B32A32_SFLOAT),"RR guides");
                auto rr_parameters=p;
                rr_parameters.Set("DLSS.Input.DiffuseAlbedo",static_cast<void*>(&albedo.ngx));
                rr_parameters.Set("DLSS.Input.SpecularAlbedo",static_cast<void*>(&albedo.ngx));
                rr_parameters.Set("GBuffer.Normals",static_cast<void*>(&normals.ngx));
                rr_parameters.Set("CreationNodeMask",1U);rr_parameters.Set("VisibilityNodeMask",1U);
                rr_parameters.Set("DLSS.Roughness.Mode",1U);
                rr_parameters.Set("DLSS.Enable.Output.Subrects",0U);
                rr_parameters.Set("DLSS.Denoise.Mode",1U);
                rr_parameters.Set("DLSS.Use.HW.Depth",0U);
                std::array<float,16> matrix{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
                rr_parameters.Set("WorldToViewMatrix",static_cast<void*>(matrix.data()));
                rr_parameters.Set("ViewToClipMatrix",static_cast<void*>(matrix.data()));
                Settings rr_settings;
                rr_settings.nr_enabled=false;rr_settings.peripheral_dlaa_enabled=false;rr_settings.auto_stereo_alignment=false;
                rr_settings.width=rr_settings.height=real?.75F:.5F;rr_settings.x_offset=rr_settings.height_offset=0;
                rr_settings.rr_center_preset=rr_settings.rr_peripheral_preset=real?0U:4U;
                auto rr_callbacks=callbacks;
                if(real)rr_callbacks.create1=reinterpret_cast<VulkanNgxCreate1>(GetProcAddress(core,"NVSDK_NGX_VULKAN_CreateFeature1"));
                FakeFeature game_rr{13,1};
                const auto initial=vulkan_backend_status();
                const auto observed_api=vulkan_command_device(cmd);
                require(bool(observed_api),"Vulkan observer for RR layout audit");
                RrLayoutAudit audit(*observed_api,color.ngx.resource.image.image,albedo.ngx.resource.image.image);
                for(unsigned frame=0;frame<(real?1U:5U);++frame) {
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    require(reinterpret_cast<PFN_vkBeginCommandBuffer>(observed(device,"vkBeginCommandBuffer"))(cmd,&begin)==VK_SUCCESS,"begin RR command");
                    const auto barrier=reinterpret_cast<PFN_vkCmdPipelineBarrier>(observed(device,"vkCmdPipelineBarrier"));
                    for(const auto* resource:{&color,&depth,&motion,&output,&albedo,&normals}) {
                        const auto& image=resource->ngx.resource.image;
                        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        b.image=image.image;b.subresourceRange=image.range;
                        b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_GENERAL;
                        b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
                        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
                        barrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
                        const VkClearColorValue fill{{resource==&albedo?.4F:resource==&depth?.5F:resource==&color?.25F:0.F,0.F,resource==&normals?1.F:0.F,1.F}};
                        load<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(cmd,image.image,VK_IMAGE_LAYOUT_GENERAL,&fill,1,&image.range);
                        if(resource==&albedo || resource==&normals || (!real && resource==&color)) {
                            b.oldLayout=VK_IMAGE_LAYOUT_GENERAL;b.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;b.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
                            barrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
                        }
                    }
                    rr_parameters.Set("GBuffer.Normals",frame==1?nullptr:static_cast<void*>(&normals.ngx));
                    NgxHandle* native_rr{};
                    if(real) {
                        const auto created=rr_callbacks.create1?rr_callbacks.create1(device,cmd,13,&rr_parameters,&native_rr):
                            real_sr.create(cmd,13,&rr_parameters,&native_rr);
                        std::printf("Native full-frame NVIDIA RR create: 0x%08X\n",created);
                        require(ngx_succeeded(created) && native_rr,"native NVIDIA RR baseline setup");
                    }
                    const auto saved_parameters=rr_parameters.values;
                    DlssFrameContract contract{};
                    require(read_ngx_frame_contract(&rr_parameters,789,13,contract),"RR frame decode");
                    fail_rr_periphery=frame==2;
                    if(frame==4)contract.mv_base_x=input_size/4;
                    if(frame==3) {
                        rr_settings.nr_enabled=true;
                        rr_settings.nr_processing_order=NrProcessingOrder::universal;
                    }
                    NgxResult result{};
                    const auto handled=evaluate_vulkan_backend(cmd,&rr_parameters,contract,rr_settings,rr_callbacks,result,
                        real?nullptr:reinterpret_cast<NgxHandle*>(&game_rr));
                    const auto status=vulkan_backend_status();
                    if(!handled)std::printf("RR bypass: %s | result=0x%08X | periphery=0x%08X\n",status.reason,result,status.peripheral_result);
                    require(handled && ngx_succeeded(result),"Vulkan RR must succeed or fall back to game RR");
                    require(rr_parameters.values==saved_parameters && matrix[0]==1.F,"RR must preserve the game's parameters and projection");
                    require(status.active==initial.active+(frame>=3?2U:1U) && status.reconstruction_feature==13,
                        "only the fully denoised center and periphery may replace game RR");
                    require(status.nr_active==initial.nr_active && !status.nr_running,
                        "headset NR must not execute in the Vulkan game pass");
                    const auto& image=output.ngx.resource.image;
                    vulkan_barrier(api,cmd,image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    VkBufferImageCopy copy{};
                    copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={output_size,output_size,1};
                    load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cmd,image.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback,1,&copy);
                    require(load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd)==VK_SUCCESS,"end RR command");
                    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                    submit.commandBufferCount=1;submit.pCommandBuffers=&cmd;
                    require(reinterpret_cast<PFN_vkQueueSubmit>(observed(device,"vkQueueSubmit"))(queue,1,&submit,VK_NULL_HANDLE)==VK_SUCCESS &&
                        load<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue)==VK_SUCCESS,"complete RR work");
                    float* pixels{};
                    require(api.MapMemory(device,memory,0,bi.size,0,reinterpret_cast<void**>(&pixels))==VK_SUCCESS,"map RR readback");
                    const auto middle=(output_size/2*output_size+output_size/2)*4;
                    if(real) {
                        const auto count=output_size*output_size*4U;
                        require(std::all_of(pixels,pixels+count,[](float value){return std::isfinite(value);}) && pixels[middle]>.01F,
                            "real RR must produce finite visible color");
                    }else {
                        require(pixels[middle]<.01F && pixels[middle+1]>.99F && pixels[1]>.99F &&
                            (frame==0 || frame==3?pixels[0]>.99F:pixels[0]<.01F),"RR center/periphery or native fallback pixels are incorrect");
                    }
                    api.UnmapMemory(device,memory);
                    if(native_rr)real_sr.release(native_rr);
                }
                if(!real)require(rr_center_calls==3 && rr_periphery_calls==3 && rr_game_calls==3,
                    "Vulkan RR must fall back for missing guides, failed periphery, or undersized full-frame motion");
                fail_rr_periphery=false;
                vulkan_release_view(789);
                require(reinterpret_cast<PFN_vkResetCommandBuffer>(observed(device,"vkResetCommandBuffer"))(cmd,0)==VK_SUCCESS,"retire RR recording");
                albedo.destroy(api);normals.destroy(api);
                std::puts("PASS Vulkan RR guide crop, separate denoised periphery and game fallback");
            }
        }
        if (!real) {
            calibration_test(cmd,queue,observed,VK_FORMAT_R32G32B32A32_SFLOAT,false,false);
            calibration_test(cmd,queue,observed,VK_FORMAT_R16G16B16A16_SFLOAT,true,false);
            calibration_test(cmd,queue,observed,VK_FORMAT_R8G8B8A8_UNORM,false,true);
        }
        std::puts("Test releasing game feature");
        if(integrated_feature)real_sr.release(integrated_feature);
        if(!integration){vulkan_release_view(123);vulkan_forget_command(cmd);vulkan_backend_release_device(device);}
        if(!real)require(releases==creations,"private feature lifetime leak");
        std::puts("Test destroying images");
        for(auto* image:{&color,&depth,&motion,&output})image->destroy(api);
        api.DestroyBuffer(device,readback,nullptr);api.FreeMemory(device,memory,nullptr);
        std::puts("Test destroying command pool");
        reinterpret_cast<PFN_vkDestroyCommandPool>(observed(device,"vkDestroyCommandPool"))(device,pool,nullptr);
        if(real) {
            // The driver-core export has a result out-parameter; it is not the
            // one-argument public SDK entry point with the same export name.
            using Shutdown=void(*)(VkDevice,NgxResult*);
            auto shutdown=reinterpret_cast<Shutdown>(GetProcAddress(core,"NVSDK_NGX_VULKAN_Shutdown1"));
            std::puts("Test shutting down NGX core");
            NgxResult shutdown_result{};
            if(shutdown){shutdown(device,&shutdown_result);require(ngx_succeeded(shutdown_result),"game NGX shutdown");}
            std::puts("Test core shutdown returned");
        }
        reinterpret_cast<PFN_vkDestroyDevice>(observed(device,"vkDestroyDevice"))(device,nullptr);
        reinterpret_cast<PFN_vkDestroyInstance>(gi(instance,"vkDestroyInstance"))(instance,nullptr);
        std::puts(integration?"PASS Vulkan layer/bootstrap, native SR interception, real inference, resize, immutable game parameters and teardown":
            real?"PASS real Vulkan SR, peripheral DLAA, pre/post NR, parameter preservation and resize":
            "PASS native Vulkan SR, peripheral DLAA, multi-pass NR before/after SR, failed-chain fallback, resize and feature lifetime");return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"FAIL Vulkan: %s\n",error.what());return 1;}
}
