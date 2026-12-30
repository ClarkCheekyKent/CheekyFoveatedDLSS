#pragma once
namespace {
struct QuadFakeChain {Microsoft::WRL::ComPtr<ID3D12Resource> texture;bool acquired{},waited{};};
std::unordered_map<XrSwapchain,QuadFakeChain> quad_fake_chains;
ID3D12Device* quad_test_device{};
unsigned quad_next_chain=5000,quad_runtime_begins{},quad_runtime_ends{};
XrViewConfigurationType quad_runtime_configuration{};
XrResult XRAPI_CALL quad_test_configurations(XrInstance,XrSystemId,uint32_t capacity,uint32_t* count,XrViewConfigurationType* types) {
    return cheeky::quad_capture::enumerate(std::vector<XrViewConfigurationType>{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO},capacity,count,types);
}
XrResult XRAPI_CALL quad_test_recommended(XrInstance,XrSystemId,XrViewConfigurationType type,uint32_t capacity,uint32_t* count,XrViewConfigurationView* views) {
    check(type==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"Quad enum leaked to stereo runtime");
    *count=2;if(!capacity)return XR_SUCCESS;if(capacity<2)return XR_ERROR_SIZE_INSUFFICIENT;
    for(unsigned i=0;i<2;++i){views[i].recommendedImageRectWidth=views[i].recommendedImageRectHeight=32;
        views[i].maxImageRectWidth=views[i].maxImageRectHeight=64;views[i].recommendedSwapchainSampleCount=views[i].maxSwapchainSampleCount=1;}
    return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_locate(XrSession,const XrViewLocateInfo* info,XrViewState* state,uint32_t capacity,uint32_t* count,XrView* views) {
    check(info->viewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&capacity==2,"Quad locate must use stereo runtime");
    *count=2;state->viewStateFlags=XR_VIEW_STATE_ORIENTATION_VALID_BIT|XR_VIEW_STATE_POSITION_VALID_BIT;
    for(unsigned i=0;i<2;++i){views[i].pose.orientation.w=1;views[i].pose.position.x=i?.032f:-.032f;
        views[i].fov={i?-.6f:-.9f,i?.9f:.6f,.8f,-.7f};}return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_begin(XrSession,const XrSessionBeginInfo* info) {
    ++quad_runtime_begins;quad_runtime_configuration=info->primaryViewConfigurationType;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_create(XrSession,const XrSwapchainCreateInfo* info,XrSwapchain* chain) {
    using Microsoft::WRL::ComPtr;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=info->width;desc.Height=info->height;
    desc.DepthOrArraySize=desc.MipLevels=1;desc.Format=static_cast<DXGI_FORMAT>(info->format);desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> texture;check(SUCCEEDED(quad_test_device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&texture))),"Quad runtime output allocation");
    *chain=h<XrSwapchain>(quad_next_chain++);quad_fake_chains[*chain].texture=texture;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_images(XrSwapchain chain,uint32_t capacity,uint32_t* count,XrSwapchainImageBaseHeader* images) {
    *count=1;if(!capacity)return XR_SUCCESS;
    reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[0].texture=quad_fake_chains.at(chain).texture.Get();return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_acquire(XrSwapchain chain,const XrSwapchainImageAcquireInfo*,uint32_t* index) {
    auto& c=quad_fake_chains.at(chain);check(!c.acquired,"Quad output double acquire");c.acquired=true;c.waited=false;*index=0;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_wait(XrSwapchain chain,const XrSwapchainImageWaitInfo*) {
    auto& c=quad_fake_chains.at(chain);check(c.acquired,"Quad wait before acquire");c.waited=true;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_release(XrSwapchain chain,const XrSwapchainImageReleaseInfo*) {
    auto& c=quad_fake_chains.at(chain);check(c.acquired&&c.waited,"Quad release before wait");c.acquired=c.waited=false;return XR_SUCCESS;
}
XrResult XRAPI_CALL quad_test_destroy(XrSwapchain chain) {quad_fake_chains.erase(chain);return XR_SUCCESS;}
std::array<XrSwapchain,2> quad_submitted_chains{};
XrResult XRAPI_CALL quad_test_end(XrSession,const XrFrameEndInfo* info) {
    ++quad_runtime_ends;check(info->layerCount==2,"Quad auxiliary layer lost");
    check(info->layers[0]->type==XR_TYPE_COMPOSITION_LAYER_QUAD,"Quad auxiliary layer replaced");
    const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[1]);
    check(projection->viewCount==2,"Quad projection not composed to stereo");
    for(unsigned eye=0;eye<2;++eye){const auto& view=projection->views[eye];quad_submitted_chains[eye]=view.subImage.swapchain;
        check(view.next==nullptr&&view.subImage.imageArrayIndex==0,"Quad output depth/slice metadata invalid");
        check(!quad_fake_chains.at(view.subImage.swapchain).acquired,"Quad output submitted before release");}
    return XR_SUCCESS;
}
void quad_capture_validation(bool dedicated_queue = false) {
    using Microsoft::WRL::ComPtr;
    reset();auto& d=instances.at(instance).dispatch;
    quad_runtime_ends=0;
    d.enumerate_view_configurations=quad_test_configurations;d.enumerate_view_configuration_views=quad_test_recommended;
    uint32_t count{};
    check(cheeky_xrEnumerateViewConfigurations(instance,1,0,&count,nullptr)==XR_SUCCESS&&count==1,"Quad capability appears without enable");
    instances.at(instance).quad_capture_enabled=true;
    check(cheeky_xrEnumerateViewConfigurations(instance,1,0,&count,nullptr)==XR_SUCCESS&&count==2,"Quad capability not exposed");
    XrViewConfigurationType short_buffer{};
    check(cheeky_xrEnumerateViewConfigurations(instance,1,1,&count,&short_buffer)==XR_ERROR_SIZE_INSUFFICIENT,"Quad enum short-buffer contract");
    std::array<XrViewConfigurationType,2> types{};
    check(cheeky_xrEnumerateViewConfigurations(instance,1,2,&count,types.data())==XR_SUCCESS&&types[1]==cheeky::quad_capture::configuration,"Quad enum missing configuration");
    instances.at(instance).quad_capture_prefer_quad=true;
    check(cheeky_xrEnumerateViewConfigurations(instance,1,2,&count,types.data())==XR_SUCCESS&&
        types[0]==cheeky::quad_capture::configuration&&types[1]==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"Quad preference must retain stereo fallback");
    instances.at(instance).quad_capture_prefer_quad=false;
    d.enumerate_view_configurations=[](XrInstance,XrSystemId,uint32_t,uint32_t*,XrViewConfigurationType*) -> XrResult {return XR_ERROR_RUNTIME_FAILURE;};
    count=777;types[0]=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MONO;
    check(cheeky_xrEnumerateViewConfigurations(instance,1,2,&count,types.data())==XR_ERROR_RUNTIME_FAILURE&&count==777&&
        types[0]==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MONO,"Negotiation diagnostics changed a failed enumeration's result/output");
    d.enumerate_view_configurations=quad_test_configurations;
    check(cheeky_xrEnumerateViewConfigurationViews(instance,1,cheeky::quad_capture::configuration,0,&count,nullptr)==XR_SUCCESS&&count==4,"Quad view size query");
    std::array<XrViewConfigurationView,4> recommended;for(auto& v:recommended)v={XR_TYPE_VIEW_CONFIGURATION_VIEW};
    check(cheeky_xrEnumerateViewConfigurationViews(instance,1,cheeky::quad_capture::configuration,3,&count,recommended.data())==XR_ERROR_SIZE_INSUFFICIENT,"Quad view short-buffer query");
    check(cheeky_xrEnumerateViewConfigurationViews(instance,1,cheeky::quad_capture::configuration,4,&count,recommended.data())==XR_SUCCESS,"Quad recommendations");
    for(const auto& v:recommended)check(v.recommendedImageRectWidth==16&&v.recommendedImageRectHeight==16,"Quad recommendation dimensions");
    ComPtr<ID3D12Debug> debug;if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;ComPtr<IDXGIAdapter> warp;ComPtr<ID3D12Device> device;
    check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))&&SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))&&
        SUCCEEDED(D3D12CreateDevice(warp.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device))),"Quad WARP device");
    quad_test_device=device.Get();ComPtr<ID3D12InfoQueue> errors;device.As(&errors);if(errors)errors->ClearStoredMessages();
    ComPtr<ID3D12CommandQueue> queue;D3D12_COMMAND_QUEUE_DESC q{};
    check(SUCCEEDED(device->CreateCommandQueue(&q,IID_PPV_ARGS(&queue))),"Quad WARP queue");
    d.begin_session=quad_test_begin;d.locate_views=quad_test_locate;d.create_swapchain=quad_test_create;d.destroy_swapchain=quad_test_destroy;
    d.enumerate_swapchain_images=quad_test_images;d.acquire_swapchain_image=quad_test_acquire;d.wait_swapchain_image=quad_test_wait;d.release_swapchain_image=quad_test_release;d.end_frame=quad_test_end;
    SessionState session;session.session=h<XrSession>(2);session.instance=instance;session.system_id=1;session.graphics_api=12;
    session.graphics_device=device.Get();session.graphics_queue=queue.Get();sessions.emplace(session.session,std::move(session));
    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};begin.primaryViewConfigurationType=cheeky::quad_capture::configuration;
    check(cheeky_xrBeginSession(h<XrSession>(2),&begin)==XR_SUCCESS&&quad_runtime_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"Quad begin-session translation");
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};locate.viewConfigurationType=cheeky::quad_capture::configuration;locate.displayTime=123;
    XrViewState state{XR_TYPE_VIEW_STATE};std::array<XrView,4> views;for(auto& view:views)view={XR_TYPE_VIEW};
    check(cheeky_xrLocateViews(h<XrSession>(2),&locate,&state,0,&count,nullptr)==XR_SUCCESS&&count==4,"Quad locate count query");
    check(cheeky_xrLocateViews(h<XrSession>(2),&locate,&state,3,&count,views.data())==XR_ERROR_SIZE_INSUFFICIENT,"Quad locate short buffer");
    check(cheeky_xrLocateViews(h<XrSession>(2),&locate,&state,4,&count,views.data())==XR_SUCCESS&&count==4,"Quad located views");
    for(unsigned eye=0;eye<2;++eye){check(views[eye].pose.position.x==views[eye+2].pose.position.x,"Quad eye pose changed");
        const auto rect=cheeky::quad_capture::inset_rect(views[eye].fov,views[eye+2].fov);
        check(rect[0]>=0&&rect[1]>=0&&std::abs(rect[2]-.5f)<.0001f&&std::abs(rect[3]-.5f)<.0001f,"Quad inset FOV geometry");}
    auto compositor=sessions.at(h<XrSession>(2)).quad_capture;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=desc.Height=32;desc.DepthOrArraySize=4;desc.MipLevels=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> source;check(SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&source))),"Quad source array");
    ComPtr<ID3D12CommandAllocator> allocator;ComPtr<ID3D12GraphicsCommandList> list;
    check(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)))&&
        SUCCEEDED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list))),"Quad source recording");
    ComPtr<ID3D12DescriptorHeap> rtvs;D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=4;
    check(SUCCEEDED(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&rtvs))),"Quad source RTVs");
    const float colors[4][4]{{1,0,0,1},{0,1,0,1},{0,0,1,1},{1,1,0,1}};
    for(unsigned i=0;i<4;++i){auto handle=rtvs->GetCPUDescriptorHandleForHeapStart();handle.ptr+=i*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};rtv.Format=desc.Format;rtv.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2DARRAY;rtv.Texture2DArray.FirstArraySlice=i;rtv.Texture2DArray.ArraySize=1;
        device->CreateRenderTargetView(source.Get(),&rtv,handle);list->ClearRenderTargetView(handle,colors[i],0,nullptr);}
    check(SUCCEEDED(list->Close()),"Quad source close");ID3D12CommandList* commands[]{list.Get()};queue->ExecuteCommandLists(1,commands);
    check(SUCCEEDED(queue->Signal(compositor->fence.Get(),++compositor->serial))&&compositor->idle(),"Quad source ready");
    SwapchainState chain;chain.swapchain=h<XrSwapchain>(4000);chain.session=h<XrSession>(2);chain.has_released=true;
    chain.create_info.format=desc.Format;chain.calibration_images={source.Get()};swapchains[chain.swapchain]=chain;
    std::array<XrCompositionLayerProjectionView,4> submitted;
    for(unsigned i=0;i<4;++i){submitted[i]={XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};submitted[i].pose=views[i].pose;submitted[i].fov=views[i].fov;
        submitted[i].subImage={chain.swapchain,{{0,0},{32,32}},i};}
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};projection.viewCount=4;projection.views=submitted.data();
    XrCompositionLayerQuad overlay{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[]{reinterpret_cast<const XrCompositionLayerBaseHeader*>(&overlay),reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)};
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};end.displayTime=123;end.layerCount=2;end.layers=layers;
    check(cheeky_xrEndFrame(h<XrSession>(2),&end)==XR_SUCCESS&&quad_runtime_ends==1,"Quad end-frame composition");
    check(projection.viewCount==4&&submitted[2].subImage.imageArrayIndex==2,"Quad caller submission modified");
    auto* readback_queue=queue.Get();
    const auto pixel_at=[&](XrSwapchain chain_id,unsigned x,unsigned y){
        const auto texture=quad_fake_chains.at(chain_id).texture;const auto output_desc=texture->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT64 bytes{};device->GetCopyableFootprints(&output_desc,0,1,0,&footprint,nullptr,nullptr,&bytes);
        D3D12_HEAP_PROPERTIES read_heap{};read_heap.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;check(SUCCEEDED(device->CreateCommittedResource(&read_heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback))),"Quad readback");
        check(SUCCEEDED(allocator->Reset())&&SUCCEEDED(list->Reset(allocator.Get(),nullptr)),"Quad readback reset");
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=texture.Get();b.Transition.StateBefore=D3D12_RESOURCE_STATE_RENDER_TARGET;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1,&b);D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=texture.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);check(SUCCEEDED(list->Close()),"Quad readback close");readback_queue->ExecuteCommandLists(1,commands);
        check(SUCCEEDED(readback_queue->Signal(compositor->fence.Get(),++compositor->serial))&&compositor->idle(),"Quad readback completion");
        void* mapped{};check(SUCCEEDED(readback->Map(0,nullptr,&mapped)),"Quad readback map");const auto* pixels=static_cast<const unsigned char*>(mapped);
        std::array<unsigned char,4> pixel{};
        std::copy_n(pixels+y*footprint.Footprint.RowPitch+x*4,pixel.size(),pixel.begin());
        readback->Unmap(0,nullptr);
        return pixel;
    };
    for(unsigned eye=0;eye<2;++eye){
        const auto rect=cheeky::quad_capture::inset_rect(views[eye].fov,views[eye+2].fov);
        const auto x=unsigned((rect[0]+rect[2]*.5f)*32),y=unsigned((rect[1]+rect[3]*.5f)*32);
        const auto wide=pixel_at(quad_submitted_chains[eye],0,0);
        const auto focus=pixel_at(quad_submitted_chains[eye],x,y);
        check(wide[eye?1:0]==255&&wide[eye?0:1]==0,"Quad peripheral pixels incorrect");
        check(focus[eye?0:2]==255&&focus[eye?2:0]==0,"Quad focus pixels incorrect");
    }

    const auto handle=h<XrSession>(2);
    auto& owner=sessions.at(handle);
    const auto local=std::filesystem::temp_directory_path()/
        (L"CheekyQuadTests-"+std::to_wstring(GetCurrentProcessId())+(dedicated_queue?L"-dedicated":L"-game"));
    check(SetEnvironmentVariableW(L"LOCALAPPDATA",local.c_str())!=FALSE,"Isolate the quad publication test profile");
    const auto profile=quad_publication_profile();
    std::filesystem::create_directories(profile.parent_path());
    std::ofstream(profile)<<"[CheekyFoveatedDLSS]\n";
    owner.quad_capture.reset();
    owner.running=false;
    instances.at(instance).quad_output_extension=true;
    begin.primaryViewConfigurationType=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    check(cheeky_xrBeginSession(handle,&begin)==XR_SUCCESS&&quad_runtime_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&
        !owner.quad_output,"A runtime without native quad views keeps the stereo session");
    owner.running=false;
    d.enumerate_view_configurations=[](XrInstance,XrSystemId,uint32_t capacity,uint32_t* n,XrViewConfigurationType* types) -> XrResult {
        return cheeky::quad_capture::enumerate(std::vector<XrViewConfigurationType>{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            cheeky::quad_capture::configuration},capacity,n,types);
    };
    d.enumerate_view_configuration_views=[](XrInstance,XrSystemId,XrViewConfigurationType type,uint32_t capacity,
        uint32_t* n,XrViewConfigurationView* sizes) -> XrResult {
        if(type!=cheeky::quad_capture::configuration)return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
        *n=4;
        if(capacity<4)return XR_ERROR_SIZE_INSUFFICIENT;
        for(unsigned i=0;i<4;++i)sizes[i].maxImageRectWidth=sizes[i].maxImageRectHeight=64;
        return XR_SUCCESS;
    };
    d.locate_views=[](XrSession,const XrViewLocateInfo* info,XrViewState* state,uint32_t capacity,
        uint32_t* n,XrView* found) -> XrResult {
        if(info->viewConfigurationType!=cheeky::quad_capture::configuration||capacity<4)return XR_ERROR_VALIDATION_FAILURE;
        *n=4;state->viewStateFlags=XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        for(unsigned i=0;i<4;++i){
            found[i].pose.orientation.w=1;
            found[i].fov=i<2?XrFovf{-.7f,.7f,.7f,-.7f}:XrFovf{-.2f,.2f,.2f,-.2f};
        }
        return XR_SUCCESS;
    };
    check(cheeky_xrBeginSession(handle,&begin)==XR_SUCCESS&&!owner.quad_output&&
        quad_runtime_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"Native quad publication defaults to off");
    owner.running=false;
    check(WritePrivateProfileStringW(L"CheekyFoveatedDLSS",L"QuadPublication",L"1",profile.c_str())!=FALSE,
        "Opt into quad publication in the test profile");
    d.begin_session=[](XrSession session,const XrSessionBeginInfo* info) -> XrResult {
        return info->primaryViewConfigurationType==cheeky::quad_capture::configuration ?
            XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED : quad_test_begin(session,info);
    };
    check(cheeky_xrBeginSession(handle,&begin)==XR_SUCCESS&&!owner.quad_output&&
        quad_runtime_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,"Rejected native quad session retries stereo");
    owner.running=false;
    d.begin_session=quad_test_begin;
    if(dedicated_queue){
        XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
        binding.device=device.Get();
        binding.queue=queue.Get();
        owner.runtime_order=create_runtime_order(binding,D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
        check(bool(owner.runtime_order),"Create the dedicated D3D12 queue with high priority or its normal fallback");
        runtime_orders.emplace(handle, owner.runtime_order);
        runtime_queue_swapchains.emplace(chain.swapchain, RuntimeQueueSwapchain{handle, owner.runtime_order});
        runtime_wait_swapchain_image=quad_test_wait;
        runtime_release_swapchain_image=quad_test_release;
        d.wait_swapchain_image=ordered_wait_swapchain_image;
        d.release_swapchain_image=ordered_release_swapchain_image;
        readback_queue=owner.runtime_order->runtime.Get();
    }
    check(cheeky_xrBeginSession(handle,&begin)==XR_SUCCESS&&quad_runtime_configuration==cheeky::quad_capture::configuration&&
        owner.view_configuration==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&owner.quad_output,
        "Any stereo DX12 application can use a runtime's native quad session");
    const auto output=std::dynamic_pointer_cast<cheeky::quad_publication::Output12>(owner.quad_output);
    check(bool(output),"DX12 session selected the native D3D12 publisher");
    check(output->captures.queue.Get()==queue.Get()&&output->uploads.queue.Get()==readback_queue,
        "Capture runs on the game queue and the quad draws use the runtime binding queue");
    locate.viewConfigurationType=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    check(cheeky_xrLocateViews(handle,&locate,&state,2,&count,views.data())==XR_SUCCESS&&count==2,
        "The application continues locating two stereo views");

    auto& app_chain=swapchains.at(chain.swapchain);
    app_chain.create_info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    app_chain.create_info.width=app_chain.create_info.height=32;
    app_chain.create_info.arraySize=4;
    app_chain.acquired_images.emplace_back(0,false);
    app_chain.acquired_index=0;
    app_chain.has_acquired=true;
    quad_fake_chains[chain.swapchain]={source,true,false};
    XrSwapchainImageWaitInfo app_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    check(cheeky_xrWaitSwapchainImage(chain.swapchain,&app_wait)==XR_SUCCESS,"Wait for the application eye image");
    ComPtr<ID3D12Fence> blocked_upload;
    check(SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&blocked_upload)))&&
        SUCCEEDED(queue->Wait(blocked_upload.Get(),1)),"Hold the DX12 capture queue behind a GPU fence");
    struct ResumeQueueOnFailure {
        ID3D12Fence* fence;
        ~ResumeQueueOnFailure() { if(fence) fence->Signal(1); }
    } resume{blocked_upload.Get()};
    check(cheeky_xrReleaseSwapchainImage(chain.swapchain,nullptr)==XR_SUCCESS&&bool(app_chain.publication_copy),
        "Application release captures the stable color array for DX12 quad output");
    if(dedicated_queue)
        check(owner.runtime_order->handoffs==2&&owner.runtime_order->failures==0,"Order application image wait and release across the queues");
    static std::array<XrSwapchain,4> quad_output_chains;
    d.end_frame=[](XrSession,const XrFrameEndInfo* info) -> XrResult {
        check(info->layerCount==2&&info->layers[0]->type==XR_TYPE_COMPOSITION_LAYER_QUAD,"Keep the application's overlay");
        const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[1]);
        check(projection->viewCount==4,"Publish four DX12 views to the runtime");
        for(unsigned i=0;i<4;++i){
            const auto& sub=projection->views[i].subImage;
            check(!quad_fake_chains.at(sub.swapchain).acquired,"Leave all runtime images released");
            quad_output_chains[i]=sub.swapchain;
        }
        return XR_SUCCESS;
    };
    projection.viewCount=2;
    for(unsigned eye=0;eye<2;++eye) submitted[eye].fov=views[eye].fov;
    output->requested_wide_percent=50;
    check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS&&!output->uploads.completed(output->uploads.serial),
        "DX12 quad frame can be released and submitted while its GPU draws are pending");
    const auto first_chains=quad_output_chains;
    check(quad_fake_chains.at(first_chains[0]).texture->GetDesc().Width==16,"DX12 half-scale wide view");
    output->requested_wide_percent=25;
    check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS&&quad_output_chains[0]!=first_chains[0]&&
        quad_output_chains[1]!=first_chains[1]&&quad_output_chains[2]==first_chains[2]&&quad_output_chains[3]==first_chains[3],
        "DX12 live scale replaces both wide chains and keeps both focus chains");
    if(dedicated_queue)
        check(owner.runtime_order->handoffs==2,"Runtime-owned quad images need no game queue handoff");
    check(quad_fake_chains.contains(first_chains[0])&&quad_fake_chains.contains(first_chains[1]),
        "Replaced wide chains remain alive until their queued draws complete");
    check(SUCCEEDED(blocked_upload->Signal(1)),"Resume the DX12 publication queue");
    resume.fence=nullptr;
    check(quad_fake_chains.at(quad_output_chains[0]).texture->GetDesc().Width==8,"DX12 quarter-scale wide view");
    for(unsigned i=0;i<4;++i){
        const auto color=pixel_at(quad_output_chains[i],0,0);
        check(color[i%2]==255&&color[1-i%2]==0&&color[2]==0,"DX12 output draws the correct stereo array slice");
    }
    check(cheeky_xrEndFrame(handle,&end)==XR_SUCCESS&&!quad_fake_chains.contains(first_chains[0])&&
        !quad_fake_chains.contains(first_chains[1]),"Completed retired wide chains are reclaimed");

    d.wait_frame=[](XrSession,const XrFrameWaitInfo*,XrFrameState*) -> XrResult { return XR_SUCCESS; };
    d.begin_frame=[](XrSession,const XrFrameBeginInfo*) -> XrResult { return XR_SUCCESS; };
    update_fg_at_frame_boundary(owner,d,true);
    const auto presenter=std::dynamic_pointer_cast<cheeky::fg::BufferedPresenter>(owner.fg);
    check(presenter&&presenter->quad_publish12,"DX12 frame generation selects the session's quad publisher");
    std::array<cheeky::fg::Image,2> fg_colors{};
    auto* upload=presenter->producer.begin();
    check(upload!=nullptr,"Prepare source images for DX12 FG publication");
    for(unsigned eye=0;eye<2;++eye)
        fg_colors[eye]=presenter->producer.region_copy(*upload,source.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,
            {{0,0},{32,32}},eye,DXGI_FORMAT_R8G8B8A8_UNORM);
    std::uint64_t ready{};
    check(fg_colors[0]&&fg_colors[1]&&presenter->producer.execute(*upload,ready),"Submit cropped DX12 eye colors");
    cheeky::fg::BufferedPair pair;
    // A BGRA game can feed RGBA frame generation. Use real GPU images in
    // both formats and check that alternating them never replaces the chains.
    auto* conversion=presenter->producer.begin();
    check(conversion!=nullptr,"Prepare BGRA native eye images");
    for(unsigned eye=0;eye<2;++eye){
        auto desc=fg_colors[eye]->texture->GetDesc();
        desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        auto native=presenter->producer.image(desc,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        check(native&&presenter->producer.record_upload(*conversion,fg_colors[eye],native->texture.Get(),desc.Format,
            false,D3D12_RESOURCE_STATE_COMMON),"Create a BGRA native eye from the same content");
        conversion->written.push_back(native);
        pair.current[eye]=std::move(native);
    }
    check(presenter->producer.execute(*conversion,ready),"Submit the BGRA native pair");
    cheeky::fg::FrameLayers frame_layers;
    cheeky::quad_publication::Views native_views{},generated{};
    check(presenter->publish_quad(pair,pair.current,submitted.data(),end.displayTime,native_views,frame_layers),
        "Publish BGRA native eyes");
    check(presenter->publish_quad(pair,fg_colors,submitted.data(),end.displayTime,generated,frame_layers),
        "Publish RGBA generated eyes into BGRA swapchains");
    for(unsigned i=0;i<4;++i){
        const auto output_chain=generated[i].subImage.swapchain;
        check(output_chain==native_views[i].subImage.swapchain,"Alternating BGRA and RGBA keeps each swapchain");
        check(quad_fake_chains.at(output_chain).texture->GetDesc().Format==DXGI_FORMAT_B8G8R8A8_UNORM,
            "The runtime swapchain retains the native format");
        const auto color=pixel_at(output_chain,0,0);
        check(color[i%2?1:2]==255&&color[0]==0,"RGBA to BGRA quad publication preserves the eye colors");
    }
    update_fg_at_frame_boundary(owner,d,false).reset();
    if(dedicated_queue){
        struct SubmissionGate {
            std::mutex mutex;
            std::condition_variable changed;
            bool entered{},released{},next_begun{};
            unsigned projected_views{};
            std::array<XrSwapchain,4> quad_chains{};
        };
        static SubmissionGate* gate;
        SubmissionGate test_gate;
        gate=&test_gate;
        d.wait_frame=[](XrSession,const XrFrameWaitInfo*,XrFrameState* frame) -> XrResult {
            frame->predictedDisplayPeriod=11111111;
            frame->predictedDisplayTime+=frame->predictedDisplayPeriod;
            frame->shouldRender=XR_TRUE;
            return XR_SUCCESS;
        };
        d.end_frame=[](XrSession,const XrFrameEndInfo* info) -> XrResult {
            if(!info->layerCount)return XR_SUCCESS;
            std::unique_lock lock(gate->mutex);
            const auto* quad=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
            gate->projected_views=quad->viewCount;
            if(quad->viewCount==gate->quad_chains.size())
                for(unsigned i=0;i<quad->viewCount;++i)gate->quad_chains[i]=quad->views[i].subImage.swapchain;
            gate->entered=true;
            gate->changed.notify_all();
            gate->changed.wait(lock,[]{return gate->released;});
            return XR_SUCCESS;
        };
        update_fg_at_frame_boundary(owner,d,true,false,false,false,true);
        const auto native=std::dynamic_pointer_cast<cheeky::fg::BufferedPresenter>(owner.fg);
        check(native&&native->native_quad_buffered,"Select buffered native quad presentation with no generation");
        native->xr.retain_space=nullptr;
        native->xr.stereo_alignment=nullptr;
        XrFrameState frame{XR_TYPE_FRAME_STATE};
        check(native->wait_frame(nullptr,&frame)==XR_SUCCESS&&native->begin_frame(nullptr)==XR_SUCCESS,
            "Start a buffered native application frame");
        app_chain.acquired_images.emplace_back(0,false);
        app_chain.acquired_index=0;
        app_chain.has_acquired=true;
        quad_fake_chains[chain.swapchain]={source,true,false};
        const auto copies_before=output->captures.full_copies.load();
        check(cheeky_xrWaitSwapchainImage(chain.swapchain,&app_wait)==XR_SUCCESS&&
            cheeky_xrReleaseSwapchainImage(chain.swapchain,nullptr)==XR_SUCCESS,
            "Release the native quad source through the normal application path");
        check(output->captures.full_copies==copies_before+1&&app_chain.publication_copy&&
            native->captured.at(chain.swapchain)==app_chain.publication_copy&&native->producer.full_copies==0,
            "The buffered submitter and fallback share one full snapshot");
        for(unsigned eye=0;eye<2;++eye){
            submitted[eye].subImage.imageRect={{3,5},{24,22}};
            submitted[eye].subImage.imageArrayIndex=eye+2;
        }
        output->requested_wide_percent=50;
        auto native_end=end;
        native_end.displayTime=frame.predictedDisplayTime;
        native_end.layerCount=1;
        native_end.layers=layers+1;
        check(native->end_frame(&native_end,{},&projection)==XR_SUCCESS,"Queue the native quad submission");
        std::thread next_frame([&]{
            XrFrameState next{XR_TYPE_FRAME_STATE};
            const bool began=native->wait_frame(nullptr,&next)==XR_SUCCESS&&native->begin_frame(nullptr)==XR_SUCCESS;
            std::lock_guard lock(test_gate.mutex);
            test_gate.next_begun=began;
            test_gate.changed.notify_all();
        });
        bool overlapped{};
        {
            std::unique_lock lock(test_gate.mutex);
            overlapped=test_gate.changed.wait_for(lock,std::chrono::seconds(3),[&]{
                return test_gate.entered&&test_gate.next_begun;
            });
            test_gate.released=true;
            test_gate.changed.notify_all();
        }
        native->stop();
        next_frame.join();
        update_fg_at_frame_boundary(owner,d,false).reset();
        check(overlapped&&test_gate.projected_views==4&&native->generated_count==0,
            "The next native frame begins while the runtime is still inside its quad EndFrame");
        check(native->producer.region_copies==0,"Draw the native quad views without additional per-eye copies");
        for(unsigned i=0;i<test_gate.quad_chains.size();++i){
            const auto chain_id=test_gate.quad_chains[i];
            const auto color=pixel_at(chain_id,0,0);
            check(i%2?(color[0]==255&&color[1]==255&&color[2]==0):
                (color[0]==0&&color[1]==0&&color[2]==255),"The shared snapshot preserves each eye's submitted array slice");
        }
        check(quad_fake_chains.at(test_gate.quad_chains[0]).texture->GetDesc().Width==12,
            "The shared snapshot preserves the submitted eye rect size");
        check(cheeky_xrEndFrame(handle,&native_end)==XR_SUCCESS&&
            output->captures.full_copies==copies_before+1,
            "Synchronous quad fallback can consume the same snapshot without another copy");
    }
    output->close();
    retire_runtime_order(handle);
    if(errors)for(UINT64 i=0;i<errors->GetNumStoredMessages();++i){SIZE_T length{};errors->GetMessage(i,nullptr,&length);std::vector<char> storage(length);
        auto* message=reinterpret_cast<D3D12_MESSAGE*>(storage.data());errors->GetMessage(i,message,&length);
        if(message->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){std::cerr<<message->pDescription<<'\n';check(false,"Quad D3D12 debug-layer error");}}
    sessions.clear();compositor.reset();swapchains.clear();quad_fake_chains.clear();quad_test_device=nullptr;
    std::filesystem::remove(profile);
    std::filesystem::remove(profile.parent_path());
    std::filesystem::remove(profile.parent_path().parent_path());
    std::filesystem::remove(local);
    std::cout<<"PASS quad capture and DX12 publication, native capability and fallback, FG output reuse and live resize (WARP, "
        <<(dedicated_queue?"dedicated runtime queue":"game queue")<<")\n";
}
}
