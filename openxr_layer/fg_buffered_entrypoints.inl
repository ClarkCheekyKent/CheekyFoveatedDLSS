// Graphics entry points used by the layer capture hooks and GPU fixtures.
// Included inside BufferedPresenter. The pacing loops use FrameBackend instead.
    std::recursive_mutex* dispatch_mutex11() const noexcept override;
    ID3D11Multithread* held_context11() const noexcept override;
    bool accept_guide_queue(const CheekyFgPair& guides,FrameGuides12& payload,bool hookless) noexcept;
    bool setup(XrSession s,const XrFns& f,ID3D12Device* dev,ID3D12CommandQueue* q) noexcept override;
    bool setup11(XrSession s,const XrFns& f,ID3D11Device* dev,std::uint64_t generation,std::recursive_mutex* dispatch) noexcept;
    bool capture11(XrSwapchain sc,unsigned index,ID3D11Texture2D* source,unsigned width,unsigned height,unsigned array,DXGI_FORMAT declared) override;
    bool capture_native11(XrSwapchain sc,ID3D11Texture2D* source,DXGI_FORMAT declared,Image* publication_copy);
    using QuadViews11 = std::array<XrCompositionLayerProjectionView,4>;
    std::function<bool(const std::array<ID3D11Texture2D*,2>&,const XrCompositionLayerProjectionView*,
        XrSpace,XrTime,QuadViews11&)> quad_publish11;
    std::function<bool(const std::array<Image,2>&,const std::array<Image,2>&,const XrCompositionLayerProjectionView*,
        XrSpace,XrTime,QuadViews11&)> quad_publish12;
    bool has_quad_output() const noexcept { return quad_publish11 || quad_publish12; }
    bool publish_quad(const Pair&,const std::array<Image,2>&,const XrCompositionLayerProjectionView*,
        XrTime,QuadViews11&,FrameLayers&);
    std::array<Image,2> quad_resolved11;
    std::array<std::uint64_t,2> quad_resolved_ids11{};
    std::array<D3D11Bridge::Image,2> quad_bridge_eyes;
    std::uint64_t quad_bridge_failures{};
    std::atomic<std::uint64_t> scene_color_bytes11{};
    bool publish_quad11(const Pair&,const std::array<Image,2>&,const XrCompositionLayerProjectionView*,
        XrTime,QuadViews11&,FrameLayers&);
    bool publish_bridged_quad11(const Pair&,const std::array<Image,2>&,const XrCompositionLayerProjectionView*,
        XrTime,QuadViews11&,FrameLayers&);
    bool capture_composed11(XrSwapchain sc,ID3D11Texture2D* source,DXGI_FORMAT format);
    bool prepare_native11(Native& job,const XrCompositionLayerProjection* projection,bool inference_slot);
    CheekyFgOverhead overhead() const noexcept override;
    CheekyFgExperimentDiagnostics experiments() const noexcept override;
    void measure_worker_memory();
    void measure_presenter_memory();
    void measure_native_nr_memory();
    void collect_color_stamps();
    void destroy_private_chain(XrSwapchain chain);
    void destroy_chains() noexcept;
    void reset() noexcept override;
    void reset_gpu_metrics();
    bool capture_quad_planes(const XrCompositionLayerProjection& raw,const XrCompositionLayerProjection& logical,
        const std::array<std::array<float,4>,2>& insets,const CheekyFgPair& pair);
    bool capture(XrSwapchain sc,unsigned,ID3D12Resource* original,unsigned,unsigned,unsigned,
                 DXGI_FORMAT declared=DXGI_FORMAT_UNKNOWN) noexcept override;
    bool ensure_chain(Chain& chain,const Image& image,bool scene=false);
    // Ends a batch of presenter_call()s. Native-cadence DLSS 5 makes them on
    // the application's own thread, which flushes its context itself.
    void flush_runtime_work() {if(interop11&&!native_nr_only)interop11->flush();}
    bool upload11(Chain& chain,const Image& source);
    bool ensure_chain11(Chain& chain,const Image& source);
    bool upload_batch11(const std::vector<std::pair<Chain*,Image>>& requests);
    bool upload_image(Chain& chain,const Image& source,bool scene=false);
    bool upload_batch(const std::vector<std::pair<Chain*,Image>>& requests);
    template<class Items> bool order_uploads(const Items& items);
    void note_direct_failure_locked(CheekyFgDirectReason reason,unsigned eye=0,const DirectRequest* request=nullptr,
    const Chain* chain=nullptr,const D3D12_RESOURCE_DESC* image=nullptr,std::int32_t api_result=0);
    bool service_direct_output(double position,Pair& result);
