#pragma once
#include <d3d11sdklayers.h>
#include <future>
namespace {
struct Quad11Chain {Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;bool acquired{},waited{};};
std::unordered_map<XrSwapchain,Quad11Chain> quad11_chains;
ID3D11Device* quad11_device{};
unsigned quad11_ends{},quad11_acquires{};
XrResult quad11_wait_result=XR_SUCCESS;
int quad11_create_fail_after=-1;
std::array<XrSwapchain,2> quad11_submitted{};
XrResult XRAPI_CALL quad11_create(XrSession,const XrSwapchainCreateInfo* info,XrSwapchain* chain) {
    if(quad11_create_fail_after==0){quad11_create_fail_after=-1;return XR_ERROR_RUNTIME_FAILURE;}
    if(quad11_create_fail_after>0)--quad11_create_fail_after;
    D3D11_TEXTURE2D_DESC desc{};desc.Width=info->width;desc.Height=info->height;desc.ArraySize=info->arraySize;desc.MipLevels=1;
    // OpenXR may expose a typed SRGB view backed by a typeless image.
    desc.Format=info->format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB?DXGI_FORMAT_R8G8B8A8_TYPELESS:static_cast<DXGI_FORMAT>(info->format);
    desc.SampleDesc.Count=1;desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    if(info->usageFlags&XR_SWAPCHAIN_USAGE_SAMPLED_BIT)desc.BindFlags|=D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    check(SUCCEEDED(quad11_device->CreateTexture2D(&desc,nullptr,&texture)),"Quad11 swapchain texture");
    *chain=h<XrSwapchain>(quad_next_chain++);quad11_chains[*chain].texture=texture;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad11_images(XrSwapchain chain,uint32_t capacity,uint32_t* count,XrSwapchainImageBaseHeader* images) {
    *count=1;if(!capacity)return XR_SUCCESS;
    check(images->type==XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR,"D3D11 session enumerated D3D12 images");
    reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[0].texture=quad11_chains.at(chain).texture.Get();return XR_SUCCESS;
}
XrResult XRAPI_CALL quad11_acquire(XrSwapchain chain,const XrSwapchainImageAcquireInfo*,uint32_t* index) {
    auto& value=quad11_chains.at(chain);check(!value.acquired,"Quad11 double acquire");
    ++quad11_acquires;value.acquired=true;value.waited=false;*index=0;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad11_wait(XrSwapchain chain,const XrSwapchainImageWaitInfo*) {
    auto& value=quad11_chains.at(chain);check(value.acquired&&!value.waited,"Quad11 wait order");
    if(quad11_wait_result==XR_SUCCESS)value.waited=true;return quad11_wait_result;
}
XrResult XRAPI_CALL quad11_release(XrSwapchain chain,const XrSwapchainImageReleaseInfo*) {
    auto& value=quad11_chains.at(chain);check(value.acquired&&value.waited,"Quad11 release order");
    value.acquired=value.waited=false;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad11_destroy(XrSwapchain chain) {quad11_chains.erase(chain);return XR_SUCCESS;}
XrResult XRAPI_CALL quad11_end(XrSession,const XrFrameEndInfo* info) {
    ++quad11_ends;check(info->layerCount==2&&info->layers[0]->type==XR_TYPE_COMPOSITION_LAYER_QUAD,"Quad11 overlay lost");
    const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[1]);
    check(projection->viewCount==2,"Quad11 leaked four views to native runtime");
    for(unsigned eye=0;eye<2;++eye){const auto& v=projection->views[eye];quad11_submitted[eye]=v.subImage.swapchain;
        check(v.next==nullptr&&v.subImage.imageArrayIndex==0&&!quad11_chains.at(v.subImage.swapchain).acquired,"Quad11 output metadata/release");}
    return XR_SUCCESS;
}
void quad_capture_d3d11_validation() {
    using Microsoft::WRL::ComPtr;
    for(const auto format:{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
        reset();quad11_ends=quad11_acquires=0;quad11_wait_result=XR_SUCCESS;
        ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;D3D_FEATURE_LEVEL level{};
        auto hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,D3D11_CREATE_DEVICE_DEBUG,nullptr,0,D3D11_SDK_VERSION,&device,&level,&context);
        if(hr==DXGI_ERROR_SDK_COMPONENT_MISSING)hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,&level,&context);
        check(SUCCEEDED(hr),"Quad11 WARP device");quad11_device=device.Get();
        ComPtr<ID3D11InfoQueue> errors;device.As(&errors);if(errors)errors->ClearStoredMessages();
        auto& owner=instances.at(instance);owner.quad_capture_enabled=owner.quad_capture_prefer_quad=true;
        auto& d=owner.dispatch;d.enumerate_view_configurations=quad_test_configurations;d.enumerate_view_configuration_views=quad_test_recommended;
        d.begin_session=quad_test_begin;d.locate_views=quad_test_locate;d.create_swapchain=quad11_create;d.destroy_swapchain=quad11_destroy;
        d.enumerate_swapchain_images=quad11_images;d.acquire_swapchain_image=quad11_acquire;d.wait_swapchain_image=quad11_wait;
        d.release_swapchain_image=quad11_release;d.end_frame=quad11_end;
        SessionState session;session.session=h<XrSession>(2);session.instance=instance;session.system_id=1;session.graphics_api=11;session.graphics_device=device.Get();
        sessions.emplace(session.session,std::move(session));const auto handle=h<XrSession>(2);
        uint32_t count{};std::array<XrViewConfigurationType,2> configurations{};
        check(cheeky_xrEnumerateViewConfigurations(instance,1,2,&count,configurations.data())==XR_SUCCESS&&
            configurations[0]==cheeky::quad_capture::configuration,"DCS-style choose-first did not select quad");
        // The application creates its swapchain before beginning the session.
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};ci.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format=format;ci.sampleCount=ci.faceCount=ci.mipCount=1;ci.width=ci.height=48;ci.arraySize=4;XrSwapchain source_chain{};
        check(cheeky_xrCreateSwapchain(handle,&ci,&source_chain)==XR_SUCCESS&&!(ci.usageFlags&XR_SWAPCHAIN_USAGE_SAMPLED_BIT),"Quad11 create mutates caller");
        D3D11_TEXTURE2D_DESC source_desc{};quad11_chains.at(source_chain).texture->GetDesc(&source_desc);
        check((source_desc.BindFlags&D3D11_BIND_SHADER_RESOURCE)!=0,"Pre-begin quad source is not sampleable");
        XrSwapchainImageD3D11KHR image{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
        check(cheeky_xrEnumerateSwapchainImages(source_chain,1,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(&image))==XR_SUCCESS,"Quad11 application image enumeration");
        const std::array<unsigned char,4> colors[]{{255,0,0,255},{0,255,0,255},{0,0,255,255},{255,255,0,255}};
        for(unsigned slice=0;slice<4;++slice){std::vector<unsigned char> pixels(48*48*4);
            for(unsigned y=0;y<48;++y)for(unsigned x=0;x<48;++x){
                const std::array<unsigned char,4> padding{255,0,255,255};const auto& color=x>=8&&x<40&&y>=4&&y<36?colors[slice]:padding;
                std::copy(color.begin(),color.end(),pixels.begin()+(y*48+x)*4);}
            context->UpdateSubresource(image.texture,slice,nullptr,pixels.data(),48*4,0);}
        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};begin.primaryViewConfigurationType=configurations[0];
        check(cheeky_xrBeginSession(handle,&begin)==XR_SUCCESS&&quad_runtime_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"D3D11 quad was rejected");
        auto compositor=sessions.at(handle).quad_capture;check(compositor&&compositor->d3d11,"No native D3D11 quad compositor");
        sessions.at(handle).quad_capture_correct_focus_fov=true;
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};locate.viewConfigurationType=begin.primaryViewConfigurationType;locate.displayTime=123;
        XrViewState state{XR_TYPE_VIEW_STATE};std::array<XrView,4> views;for(auto& v:views)v={XR_TYPE_VIEW};
        check(cheeky_xrLocateViews(handle,&locate,&state,4,&count,views.data())==XR_SUCCESS&&count==4,"Quad11 locate");
        uint32_t index{};XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        check(cheeky_xrAcquireSwapchainImage(source_chain,&acquire,&index)==XR_SUCCESS&&cheeky_xrWaitSwapchainImage(source_chain,&wait)==XR_SUCCESS&&
            cheeky_xrReleaseSwapchainImage(source_chain,&release)==XR_SUCCESS,"Quad11 source lifecycle");
        std::array<XrCompositionLayerProjectionView,4> submitted;
        for(unsigned i=0;i<4;++i){submitted[i]={XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};submitted[i].pose=views[i].pose;
            submitted[i].fov=views[i%2].fov; // Reproduce DCS's incorrect focus FOV.
            submitted[i].subImage={source_chain,{{8,4},{32,32}},i};}
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};projection.viewCount=4;projection.views=submitted.data();
        XrCompositionLayerQuad overlay{XR_TYPE_COMPOSITION_LAYER_QUAD};
        const XrCompositionLayerBaseHeader* layers[]{reinterpret_cast<const XrCompositionLayerBaseHeader*>(&overlay),reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)};
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};end.displayTime=123;end.layerCount=2;end.layers=layers;
        D3D11_VIEWPORT viewport{3,4,19,21,.2f,.8f};context->RSSetViewports(1,&viewport);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        context->VSSetShader(compositor->d3d11->vs.Get(),nullptr,0);
        check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS&&quad11_ends==1,"Quad11 full application submission");
        D3D11_PRIMITIVE_TOPOLOGY topology{};context->IAGetPrimitiveTopology(&topology);D3D11_VIEWPORT restored{};UINT n=1;context->RSGetViewports(&n,&restored);
        ComPtr<ID3D11VertexShader> vertex;context->VSGetShader(&vertex,nullptr,nullptr);
        check(topology==D3D11_PRIMITIVE_TOPOLOGY_LINELIST&&restored.TopLeftX==3&&restored.Width==19&&vertex.Get()==compositor->d3d11->vs.Get(),"Quad11 changed game context state");
        check(projection.viewCount==4&&submitted[2].fov.angleLeft==views[0].fov.angleLeft&&submitted[2].subImage.imageArrayIndex==2,"Quad11 changed caller projection");
        for(unsigned eye=0;eye<2;++eye){auto texture=quad11_chains.at(quad11_submitted[eye]).texture;D3D11_TEXTURE2D_DESC desc{};texture->GetDesc(&desc);
            desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=desc.MiscFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> staging;check(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&staging)),"Quad11 readback texture");
            context->CopyResource(staging.Get(),texture.Get());D3D11_MAPPED_SUBRESOURCE mapped{};
            check(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)),"Quad11 readback map");
            const auto* pixels=static_cast<const unsigned char*>(mapped.pData);const auto rect=cheeky::quad_capture::inset_rect(views[eye].fov,views[eye+2].fov);
            const auto x=unsigned((rect[0]+rect[2]*.5f)*32),y=unsigned((rect[1]+rect[3]*.5f)*32);const auto* center=pixels+y*mapped.RowPitch+x*4;
            check(pixels[eye?1:0]==255&&pixels[eye?0:1]==0&&pixels[2]==0,"Quad11 periphery/slice/source rectangle wrong");
            check(center[eye?0:2]==255&&center[eye?2:0]==0,"Quad11 focus/slice/FOV correction wrong");context->Unmap(staging.Get(),0);}
        end.displayTime=777;
        check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS,"Quad11 fixed inset cannot recover an unmatched display time");end.displayTime=123;
        const auto previous_ends=quad11_ends;
        quad11_wait_result=XR_TIMEOUT_EXPIRED;const auto before=quad11_acquires;
        sessions.at(handle).native_frame_begun=true;
        check(cheeky_xrEndFrame(handle,&end)==XR_ERROR_RUNTIME_FAILURE&&quad11_ends==previous_ends&&sessions.at(handle).native_frame_begun,
            "Quad11 wait timeout falsely completed an OpenXR frame");
        quad11_wait_result=XR_SUCCESS;
        check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS&&quad11_acquires==before+2&&!sessions.at(handle).native_frame_begun,
            "Quad11 wait retry double-acquired pending image or lost frame state");
        context->ClearState();context->Flush();
        if(errors)for(UINT64 i=0;i<errors->GetNumStoredMessages();++i){SIZE_T size{};errors->GetMessage(i,nullptr,&size);std::vector<char> storage(size);
            auto* message=reinterpret_cast<D3D11_MESSAGE*>(storage.data());errors->GetMessage(i,message,&size);
            if(message->Severity<=D3D11_MESSAGE_SEVERITY_ERROR){std::cerr<<message->pDescription<<'\n';check(false,"Quad11 D3D11 debug-layer error");}}
        sessions.clear();compositor.reset();swapchains.clear();quad11_chains.clear();quad11_device=nullptr;
    }
    std::cout<<"PASS D3D11 quad selection/session/submission, pre-begin sampleable images, array/crop/SRGB pixels, DCS focus FOV, context state and wait recovery (WARP)\n";
}

void quad_publication_d3d11_validation() {
    using namespace cheeky::quad_publication;
    reset();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    auto status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    if (status == DXGI_ERROR_SDK_COMPONENT_MISSING) status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP,
        nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    check(SUCCEEDED(status), "Quad publication WARP device");
    quad11_device = device.Get();
    const auto handle = h<XrSession>(2);
    auto& d = instances.at(instance).dispatch;
    d.enumerate_view_configurations = [](XrInstance, XrSystemId, uint32_t capacity, uint32_t* count, XrViewConfigurationType* types) -> XrResult {
        return cheeky::quad_capture::enumerate(std::vector<XrViewConfigurationType>{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            cheeky::quad_capture::configuration}, capacity, count, types);
    };
    d.enumerate_view_configuration_views = [](XrInstance, XrSystemId, XrViewConfigurationType type, uint32_t capacity,
        uint32_t* count, XrViewConfigurationView* views) -> XrResult {
        check(type == cheeky::quad_capture::configuration && capacity == 4, "Query native quad size");
        *count = 4;
        for (unsigned i = 0; i < 4; ++i) {
            views[i].recommendedImageRectWidth = views[i].recommendedImageRectHeight = i < 2 ? 16 : 24;
            views[i].maxImageRectWidth = 64;
            views[i].maxImageRectHeight = i < 2 ? 20 : 64;
        }
        return XR_SUCCESS;
    };
    d.locate_views = [](XrSession, const XrViewLocateInfo* info, XrViewState* state, uint32_t capacity,
        uint32_t* count, XrView* views) -> XrResult {
        check(info->viewConfigurationType == cheeky::quad_capture::configuration && capacity == 4, "Locate native quad views");
        *count = 4;
        state->viewStateFlags = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        for(unsigned i = 0; i < 4; ++i) {
            views[i].pose.orientation.w = 1.f;
            views[i].pose.position.x = i % 2 ? .032f : -.032f;
            views[i].fov = i < 2 ? XrFovf{-.7f, .7f, .7f, -.7f} : XrFovf{-.2f, .2f, .2f, -.2f};
        }
        return XR_SUCCESS;
    };
    d.create_swapchain = quad11_create; d.destroy_swapchain = quad11_destroy; d.enumerate_swapchain_images = quad11_images;
    d.acquire_swapchain_image = quad11_acquire; d.wait_swapchain_image = quad11_wait; d.release_swapchain_image = quad11_release;
    SessionState session;
    session.session = handle; session.instance = instance; session.system_id = 1;
    session.graphics_api = 11; session.graphics_device = device.Get();
    auto output = prepare_quad_output11(instance, d, session, 100);
    check(bool(output), "Prepare native quad output");
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    XrViewState state{XR_TYPE_VIEW_STATE};
    uint32_t count{};
    std::array<XrView, 2> wide{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
    check(output->locate_stereo(&locate, &state, 2, &count, wide.data()) == XR_SUCCESS && count == 2,
        "Game still locates two wide views");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 48; desc.ArraySize = 2; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D11Texture2D> packed;
    check(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &packed)), "Stereo app source");
    for (unsigned eye = 0; eye < 2; ++eye) {
        std::array<uint32_t, 48 * 48> pixels{};
        for (unsigned y = 4; y < 36; ++y) for (unsigned x = 8; x < 40; ++x) {
            const bool center = x >= 17 && x < 31 && y >= 13 && y < 27;
            pixels[y * 48 + x] = center ? (eye ? 0xff00ffff : 0xffff0000) : (eye ? 0xff00ff00 : 0xff0000ff);
        }
        context->UpdateSubresource(packed.Get(), eye, nullptr, pixels.data(), 48 * 4, 0);
    }
    auto snapshot = copy_for_quad_output11(packed.Get(), desc.Format, {});
    check(bool(snapshot), "Snapshot array before release");
    EyeInputs inputs{};
    std::array<XrCompositionLayerProjectionView, 2> stereo{};
    for (unsigned eye = 0; eye < 2; ++eye) {
        stereo[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        stereo[eye].pose = wide[eye].pose; stereo[eye].fov = wide[eye].fov;
        inputs[eye].texture11 = snapshot->texture11.Get(); inputs[eye].format = desc.Format;
        inputs[eye].image = {XR_NULL_HANDLE, {{8, 4}, {32, 32}}, eye};
    }
    Views views{};
    quad11_wait_result = XR_TIMEOUT_EXPIRED;
    check(!output->write(inputs, stereo.data(), XR_NULL_HANDLE, 100, views), "Quad image wait must not publish");
    quad11_wait_result = XR_SUCCESS;
    check(output->write(inputs, stereo.data(), XR_NULL_HANDLE, 200, views), "Publish four D3D11 views after retry");
    check(output->estimated_bytes == 2ull * (32 * 20 + 8 * 8) * 4, "Quad bytes use source pixels capped by the runtime");
    for (unsigned i = 0; i < 4; ++i) {
        const auto& chain = quad11_chains.at(views[i].subImage.swapchain);
        const auto& extent = views[i].subImage.imageRect.extent;
        check(extent.width == (i < 2 ? 32 : 8) && extent.height == (i < 2 ? 20 : 8),
            "Wide view keeps source detail to the runtime limit and inset keeps its crop detail");
        check(!chain.acquired && views[i].pose.position.x == stereo[i % 2].pose.position.x &&
            views[i].fov.angleLeft == (i < 2 ? -.7f : -.2f), "Quad view released with the expected pose and FOV");
        chain.texture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> readback;
        check(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &readback)), "Quad publication staging");
        context->CopyResource(readback.Get(), chain.texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "Quad publication pixel readback");
        constexpr uint32_t expected[]{0xff0000ff, 0xff00ff00, 0xffff0000, 0xff00ffff};
        check(*static_cast<const uint32_t*>(mapped.pData) == expected[i], "Wide and focus samples use correct source rect and array slice");
        context->Unmap(readback.Get(), 0);
    }
    for (auto& input : inputs) input.image.imageRect.extent = {24, 24};
    check(output->write(inputs, stereo.data(), XR_NULL_HANDLE, 300, views) && quad11_chains.size() == 8,
        "Changing source resolution retains the old chains until the GPU retires their draws");
    output->collect_retired(true);
    check(quad11_chains.size() == 4, "Completed quad chains retire after resizing");
    check(output->estimated_bytes == 2ull * (24 * 20 + 6 * 6) * 4, "Quad bytes follow the new source size");
    output.reset();
    check(quad11_chains.empty(), "Quad output swapchains retired");
    output = prepare_quad_output11(instance, d, session, 50);
    check(output && output->write(inputs, stereo.data(), XR_NULL_HANDLE, 400, views), "Publish half-resolution wide views");
    for (unsigned i = 0; i < 4; ++i) {
        const auto extent = views[i].subImage.imageRect.extent;
        const int expected_size = i < 2 ? 12 : 6;
        check(extent.width == expected_size && extent.height == expected_size, "Periphery scale affects only the wide views");
    }
    check(output->estimated_bytes == 2ull * (12 * 12 + 6 * 6) * 4, "Scaled quad bytes include the full focus crop");
    std::array<XrSwapchain,4> initial{};
    for(unsigned i=0;i<4;++i)initial[i]=views[i].subImage.swapchain;
    output->requested_wide_percent=25;
    quad11_create_fail_after=1;
    check(output->write(inputs,stereo.data(),XR_NULL_HANDLE,410,views)&&quad11_chains.size()==4,
        "Failure to allocate the right wide view keeps the old set usable");
    for(unsigned i=0;i<4;++i)check(views[i].subImage.swapchain==initial[i],"No partial live resize after allocation failure");
    output->requested_wide_percent=75;
    check(output->write(inputs,stereo.data(),XR_NULL_HANDLE,420,views)&&quad11_chains.size()==6,
        "A new scale retries immediately and replaces only the wide pair");
    for(unsigned i=0;i<4;++i){
        const auto& sub=views[i].subImage;
        const int size=i<2?18:6;
        check(sub.imageRect.extent.width==size&&sub.imageRect.extent.height==size&&
            (sub.swapchain==initial[i])==(i>=2),"Live scale changes both dimensions of both wide views and reuses focus chains");
    }
    output->collect_retired(true);
    check(quad11_chains.size()==4,"Live resize releases the previous wide pair after GPU completion");
    output->requested_wide_percent=25;
    check(output->write(inputs,stereo.data(),XR_NULL_HANDLE,430,views)&&output->estimated_bytes==4ull*6*6*4,
        "Switching to 25 percent live reduces the wide allocation");
    output->collect_retired(true);
    output->requested_wide_percent=50;
    check(output->write(inputs,stereo.data(),XR_NULL_HANDLE,440,views),"Reapply the original scale in the same session");
    output->collect_retired(true);
    {
        using namespace cheeky::fg;
        session.running=true;
        session.view_configuration=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        session.quad_output=output;
        d.wait_frame=[](XrSession,const XrFrameWaitInfo*,XrFrameState* frame) -> XrResult {
            frame->predictedDisplayTime=700;frame->predictedDisplayPeriod=11;frame->shouldRender=XR_TRUE;
            return XR_SUCCESS;
        };
        d.begin_frame=[](XrSession,const XrFrameBeginInfo*) -> XrResult {return XR_SUCCESS;};
        d.end_frame=quad11_end;
        update_fg_at_frame_boundary(session,d,true);
        check(!session.fg,"Quad publication rejects other D3D12 FG modes");
        update_fg_at_frame_boundary(session,d,true,false,false,true);
        const auto buffered=std::dynamic_pointer_cast<BufferedPresenter>(session.fg);
        check(buffered&&buffered->interop11&&buffered->quad_publish11&&!buffered->native11,
            "The combined mode selects a D3D12 bridge and quad output");
        const auto capture_eyes=[&](BufferedPresenter& presenter) {
            std::array<Image,2> eyes{};
            check(presenter.interop11->capture(h<XrSwapchain>(501),packed.Get(),[&](ID3D12Resource* shared){
                auto* commands=presenter.producer.begin();
                if(!commands)return false;
                const auto captured=presenter.producer.copy(*commands,shared,D3D12_RESOURCE_STATE_COMMON,DXGI_FORMAT_R8G8B8A8_UNORM);
                if(!captured){commands->list->Close();return false;}
                for(unsigned eye=0;eye<2;++eye)eyes[eye]=presenter.producer.crop(*commands,captured,{{8,4},{24,24}},eye);
                std::uint64_t ticket{};
                return presenter.producer.execute(*commands,ticket)&&eyes[0]&&eyes[1];
            }),"Capture a stereo pair into D3D12");
            return eyes;
        };
        auto& presenter=*buffered;
        auto eyes=capture_eyes(presenter);
        std::array<XrSwapchain,4> chains{};
        for(unsigned i=0;i<4;++i)chains[i]=views[i].subImage.swapchain;
        BufferedPair pair;
        FrameLayers layers;
        check(presenter.publish_quad11(pair,eyes,stereo.data(),500,views,layers),"Publish D3D12 native eyes into four runtime views");
        const auto shared=presenter.quad_bridge_eyes[0].shared11;
        std::swap(eyes[0],eyes[1]);
        check(presenter.publish_quad11(pair,eyes,stereo.data(),600,views,layers),"Publish later D3D12 eyes through the same bridge");
        check(quad11_chains.size()==4&&presenter.quad_bridge_eyes[0].shared11.Get()==shared.Get(),
            "Bridged frames reuse the staging pair and do not allocate stereo swapchains");
        constexpr uint32_t expected[]{0xff00ff00,0xff0000ff,0xff00ffff,0xffff0000};
        for(unsigned i=0;i<4;++i){
            check(views[i].subImage.swapchain==chains[i],"Bridged frames reuse the session's four quad swapchains");
            const auto& texture=quad11_chains.at(chains[i]).texture;
            texture->GetDesc(&desc);
            desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> staging;
            check(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&staging)),"Bridged quad readback texture");
            context->CopyResource(staging.Get(),texture.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            check(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)),"Bridged quad readback");
            const auto pixel=*static_cast<const uint32_t*>(mapped.pData);
            context->Unmap(staging.Get(),0);
            check(pixel==expected[i],"Bridged quad draws sample the new source in the correct eye and crop");
        }
        update_fg_at_frame_boundary(session,d,false);
        check(!session.fg&&quad11_chains.size()==4,"Disabling FG leaves the session's quad output active");

        update_fg_at_frame_boundary(session,d,true,false,true,true);
        const auto native=std::dynamic_pointer_cast<BufferedPresenter>(session.fg);
        check(native&&native->native_nr_only&&native->interop11&&native->quad_publish11,
            "DLSS 5 alone selects the native-cadence quad bridge");
        auto nr=std::make_unique<NativeNrBackendFixture>(*native);
        const auto* model=nr.get();
        nr->source=capture_eyes(*native);
        nr->output=std::move(native->backend);
        native->backend=std::move(nr);
        static unsigned native_ends{};
        native_ends=0;
        native->xr.end_frame=[](XrSession,const XrFrameEndInfo* end) -> XrResult {
            if(end->displayTime!=700||end->layerCount!=1)return XR_ERROR_VALIDATION_FAILURE;
            const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(end->layers[0]);
            if(projection->viewCount!=4)return XR_ERROR_VALIDATION_FAILURE;
            for(unsigned i=0;i<4;++i){
                const auto& sub=projection->views[i].subImage;
                const auto chain=quad11_chains.find(sub.swapchain);
                const auto expected_extent=i<2?12:6;
                if(chain==quad11_chains.end()||chain->second.acquired||sub.imageRect.extent.width!=expected_extent)
                    return XR_ERROR_VALIDATION_FAILURE;
            }
            ++native_ends;
            return XR_SUCCESS;
        };
        XrFrameState native_frame{XR_TYPE_FRAME_STATE};
        check(native->wait_frame(nullptr,&native_frame)==XR_SUCCESS&&native_frame.predictedDisplayPeriod==11,
            "DLSS 5 quad mode keeps the runtime frame period");
        check(native->begin_frame(nullptr)==XR_SUCCESS,"DLSS 5 quad mode begins one native frame");
        XrCompositionLayerProjection scene{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        scene.viewCount=2;scene.views=stereo.data();
        scene.space=h<XrSpace>(701);
        sessions[handle].instance=instance;
        sessions.at(handle).calibration_local_space=scene.space;
        const auto* header=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&scene);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime=native_frame.predictedDisplayTime;end.layerCount=1;end.layers=&header;
        auto finishing=std::async(std::launch::async,[&]{native->finish_application_frame();});
        const bool held=finishing.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
        const auto result=native->end_frame(&end,{},&scene);
        finishing.get();
        check(held,"Switching modes waits for the native DLSS 5 quad frame to finish");
        check(result==XR_SUCCESS&&native_ends==1&&model->processed==1&&model->generated==0&&!native->started&&
            quad11_chains.size()==4,"DLSS 5 alone processes and submits one native frame through the existing quad swapchains");
        update_fg_at_frame_boundary(session,d,false);
    }
    session.running = true;
    session.quad_output = output;
    sessions.insert_or_assign(handle, std::move(session));
    CheekyQuadPublicationV1 published{1, sizeof(CheekyQuadPublicationV1)};
    check(!CheekyQuad_GetPublicationV1(&published), "Allocated views are hidden until the runtime accepts a submission");
    XrCompositionLayerProjection submitted{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    submitted.viewCount = unsigned(views.size());
    submitted.views = views.data();
    report_publication(handle, submitted);
    check(CheekyQuad_GetPublicationV1(&published) && published.width[0] == 12 && published.height[1] == 12 &&
        published.width[2] == 6 && published.height[3] == 6, "Quad telemetry reports the submitted wide and focus extents");
    sessions.at(handle).running = false;
    check(!CheekyQuad_GetPublicationV1(&published), "Stopped sessions clear quad telemetry");
    sessions.erase(handle);
    output.reset();
    quad11_device = nullptr;
    std::cout << "PASS native and D3D12-bridged quad publication, view order, pixels, reuse and wait recovery (WARP)\n";
}
}
