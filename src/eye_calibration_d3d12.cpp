#include "eye_calibration_d3d12.hpp"
#include "eye_calibration_pixels.hpp"
#include "debug_marker12.hpp"
#include "debug_number12.hpp"
#include "graphics_observer.hpp"
#include "d3d12_native.hpp"
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <vector>

namespace cheeky::foveated_dlss {
using Microsoft::WRL::ComPtr;
namespace {
constexpr unsigned marker_size = calibration_marker_size;
constexpr GUID list_key{0x4f637a10, 0x6e74, 0x4a72, {0x81, 0x9a, 0x39, 0xd5, 0x21, 0x36, 0x8b, 0xf1}};
std::atomic<std::uint64_t> next_list_id{1};
thread_local bool internal_work{};
struct Registry {
    std::mutex mutex;
    // Keep recordings alive even when the host stops or changes devices.
    std::vector<std::shared_ptr<Calibration12Frame>> frames;
};
Registry& registry() {
    static auto* r = new Registry;
    return *r;
}
void retire(std::uint64_t) noexcept;

class ListLifetime final : public IUnknown {
    std::atomic<ULONG> refs{1};

  public:
    const std::uint64_t id{next_list_id++};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown))
            return E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refs;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n = --refs;
        if (!n) {
            retire(id);
            delete this;
        }
        return n;
    }
};
std::uint64_t list_id(ID3D12GraphicsCommandList* list, bool create) {
    const auto native = native_d3d12_interface(list);
    if (!native) return 0;
    list = native.Get();
    IUnknown* value{};
    UINT bytes = sizeof(value);
    if (SUCCEEDED(list->GetPrivateData(list_key, &bytes, &value)) && value) {
        const auto id = static_cast<ListLifetime*>(value)->id;
        value->Release();
        return id;
    }
    if (!create)
        return 0;
    auto* tag = new ListLifetime;
    const auto id = tag->id;
    const auto hr = list->SetPrivateDataInterface(list_key, tag);
    tag->Release();
    return SUCCEEDED(hr) ? id : 0;
}
struct Patch {
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes{};
    bool used{};
};
struct SupportReadback {
    std::shared_ptr<CalibrationImageMemory> memory;
    Patch patch;
    CalibrationImageRequestPtr request;
    bool published{};
};
struct FencePoint {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 signal{};
    bool active{}, failed{};
};
struct Segment {
    std::vector<FencePoint> points;
    UINT64 frequency{};
    std::uint64_t recording{};
    bool used{}, submitted{}, retired{};
    bool untracked{};
};
bool buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap_type, UINT64 size, ComPtr<ID3D12Resource>& out) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heap_type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     heap_type == D3D12_HEAP_TYPE_READBACK
                                                         ? D3D12_RESOURCE_STATE_COPY_DEST
                                                         : D3D12_RESOURCE_STATE_GENERIC_READ,
                                                     nullptr, IID_PPV_ARGS(&out)));
}
void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, UINT subresource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after)
        return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, subresource, before, after};
    list->ResourceBarrier(1, &barrier);
}
bool texture_supported(const D3D12_RESOURCE_DESC& d, unsigned slice) {
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width <= UINT32_MAX && d.MipLevels &&
           d.DepthOrArraySize > slice && d.SampleDesc.Count == 1 && calibration_pixel_bytes(d.Format);
}
} // namespace

struct Calibration12Frame {
    std::mutex mutex;
    ComPtr<ID3D12Device> device;
    std::array<Patch, calibration_patch_count> patches;
    std::array<unsigned, 2> capture_counts{};
    std::array<std::uint32_t, calibration_patch_count> patch_codes{};
    std::array<unsigned, calibration_patch_count> patch_mirrors{};
    std::array<CalibrationTrackingPatch, calibration_patch_count> tracking{};
    std::array<std::array<std::uint32_t, calibration_placement_count>, 2> stamp_codes{};
    std::array<bool, 2> marker_locators{};
    std::array<DebugMarker12, 2> debug_markers;
    std::array<SupportReadback, 4> support;
    std::array<SupportReadback, 2> search_readbacks;
    std::array<CalibrationSearchPtr, 2> searches;
    std::array<std::array<float, 4>, 2> search_bounds{};
    // Four timed segments plus bounded lifetime tracking for source refreshes
    // while an alternating-eye submission waits for its second source.
    std::array<Segment, 12> segments;
    std::array<ComPtr<ID3D12Resource>, 2> markers;
    std::array<DXGI_FORMAT, 2> marker_formats{};
    ComPtr<ID3D12Resource> number_upload,number_target;
    DebugNumber12 number_gpu;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT number_footprint{};
    DXGI_FORMAT number_format{};unsigned number_value{},number_cell{};
    std::array<std::uint32_t, 2> marker_codes{};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> marker_footprints{};
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12Resource> timestamps;
    std::array<ComPtr<ID3D12CommandAllocator>, 2> allocators;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 2> lists;
    bool invalid{};
    Calibration12Failure failure{};
    std::uint64_t asynchronous_allocations{};
};
namespace {
void search_copy(Calibration12Frame& f, ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
    unsigned subresource, unsigned eye, const CalibrationSearchPtr& request, std::array<float, 4> bounds) noexcept {
    if (!request) return;
    request->capture_started_ms=calibration_clock_ms();
    try {
        auto& capture = f.search_readbacks[eye];
        f.searches[eye] = request; f.search_bounds[eye] = bounds;
        request->copy_issued_ms = GetTickCount64();
        request->texture_identity = reinterpret_cast<std::uintptr_t>(texture);
        auto desc = texture->GetDesc(); desc.DepthOrArraySize = desc.MipLevels = 1;
        f.device->GetCopyableFootprints(&desc, 0, 1, 0, &capture.patch.footprint, nullptr, nullptr, &capture.patch.bytes);
        capture.memory = reserve_calibration_image_memory(capture.patch.bytes);
        if (!capture.memory || !buffer(f.device.Get(), D3D12_HEAP_TYPE_READBACK, capture.patch.bytes, capture.patch.buffer)) {
            capture.memory.reset(); request->ready = true; return;
        }
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = texture; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = subresource;
        dst.pResource = capture.patch.buffer.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = capture.patch.footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        request->copy_recorded_ms=calibration_clock_ms();
        request->setup_ms=request->copy_recorded_ms-request->capture_started_ms;
        capture.patch.used = true;
    } catch (...) { request->ready = true; }
}
void search_poll(Calibration12Frame& f) noexcept {
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& capture = f.search_readbacks[eye];
        if (!capture.patch.used || capture.published) continue;
        CalibrationSearchImage image;
        void* data{};
        const D3D12_RANGE range{0, SIZE_T(capture.patch.bytes)};
        auto& request = f.searches[eye];
        const auto map_start=calibration_clock_ms();
        ++request->map_polls;
        request->map_result = f.segments[2 + eye].submitted ? capture.patch.buffer->Map(0, &range, &data) : E_PENDING;
        request->map_cpu_ms+=calibration_clock_ms()-map_start;
        request->readback_ready_ms = GetTickCount64();
        if (SUCCEEDED(request->map_result)) request->readback_wall_ms=calibration_clock_ms()-request->copy_recorded_ms;
        if (SUCCEEDED(request->map_result)) {
            const auto& d = capture.patch.footprint.Footprint;
            try { image = calibration_search_image(static_cast<const unsigned char*>(data) + capture.patch.footprint.Offset,
                d.RowPitch, d.Width, d.Height, d.Format, f.search_bounds[eye], true); } catch (...) {}
            const D3D12_RANGE empty{0, 0}; capture.patch.buffer->Unmap(0, &empty);
        }
        calibration_search_start(f.searches[eye], std::move(image));
        capture.published = true; capture.patch.buffer.Reset(); capture.memory.reset();
    }
}
// Called within the existing COPY_SOURCE interval; no compute state changes.
void support_copy(Calibration12Frame& f, ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
    unsigned subresource, unsigned index, const CalibrationImageRequestPtr& request) noexcept {
    try {
        auto desc = texture->GetDesc();
        desc.DepthOrArraySize = desc.MipLevels = 1;
        auto& capture = f.support[index];
        capture.request = request;
        f.device->GetCopyableFootprints(&desc, 0, 1, 0, &capture.patch.footprint, nullptr, nullptr, &capture.patch.bytes);
        capture.memory = reserve_calibration_image_memory(capture.patch.bytes);
        if (!capture.memory) { fail_calibration_image(request, index, "readback_memory_limit"); return; }
        if (!buffer(f.device.Get(), D3D12_HEAP_TYPE_READBACK, capture.patch.bytes, capture.patch.buffer)) {
            capture.memory.reset(); fail_calibration_image(request, index, "readback_allocation_failed"); return;
        }
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = texture; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = subresource;
        dst.pResource = capture.patch.buffer.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = capture.patch.footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        capture.patch.used = true;
    } catch (...) { fail_calibration_image(request, index, "readback_allocation_failed"); }
}
void support_poll(Calibration12Frame& f) noexcept {
    for (unsigned i = 0; i < f.support.size(); ++i) {
        auto& capture = f.support[i];
        if (!capture.patch.used || capture.published) continue;
        // Never map data from a discarded or unobserved source recording.
        const auto& segment = f.segments[i];
        if (!segment.submitted) {
            fail_calibration_image(capture.request, i, "recording_not_submitted");
        } else {
            void* data{};
            const D3D12_RANGE range{0, SIZE_T(capture.patch.bytes)};
            if (SUCCEEDED(capture.patch.buffer->Map(0, &range, &data))) {
                complete_calibration_image(capture.request, i,
                    static_cast<const unsigned char*>(data) + capture.patch.footprint.Offset,
                    capture.patch.footprint.Footprint.RowPitch);
                const D3D12_RANGE empty{0, 0}; capture.patch.buffer->Unmap(0, &empty);
            } else fail_calibration_image(capture.request, i, "readback_map_failed");
        }
        capture.published = true;
    }
}
bool completed(const Segment& s) {
    if (s.untracked)
        return false;
    if (!s.used)
        return true;
    if (!s.submitted)
        return s.retired;
    for (const auto& p : s.points)
        if (p.active && (p.failed || p.fence->GetCompletedValue() < p.signal))
            return false;
    return true;
}
bool reusable(const Calibration12Frame& f) {
    if (FAILED(f.device->GetDeviceRemovedReason()))
        return true;
    for (const auto& s : f.segments)
        if (!completed(s) || (s.used && !s.retired))
            return false;
    return true;
}
void retire(std::uint64_t id) noexcept {
    if (!id || internal_work)
        return;
    std::lock_guard execution_lock(calibration12_execution_mutex());
    auto& r = registry();
    std::lock_guard registry_lock(r.mutex);
    for (const auto& f : r.frames) {
        std::lock_guard lock(f->mutex);
        for (auto& s : f->segments)
            if (s.used && s.recording == id) {
                s.retired = true;
                if (!s.submitted) {
                    f->invalid = true;
                    f->failure = {"recording_retired_without_observed_submit"};
                }
            }
    }
}
bool initialize(Calibration12Frame& f, std::uint64_t& allocations) {
    if (!f.queries) {
        D3D12_QUERY_HEAP_DESC desc{};
        desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        desc.Count = 8;
        if (FAILED(f.device->CreateQueryHeap(&desc, IID_PPV_ARGS(&f.queries))))
            return false;
        ++allocations;
    }
    if (!f.timestamps) {
        if (!buffer(f.device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(UINT64) * 8, f.timestamps))
            return false;
        ++allocations;
    }
    return true;
}
bool signal(Calibration12Frame& f, Segment& s, ID3D12CommandQueue* queue) noexcept {
    // A list may be resubmitted on another queue. Each queue needs its own
    // fence timeline; a higher signal from one queue cannot retire another.
    const bool previously_untracked = s.untracked;
    s.untracked = true;
    try {
        FencePoint* point{};
        for (auto& p : s.points)
            if (p.queue.Get() == queue) {
                point = &p;
                break;
            }
        if (!point) {
            FencePoint p;
            p.queue = queue;
            if (FAILED(f.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence))))
                return false;
            s.points.push_back(std::move(p));
            point = &s.points.back();
            ++f.asynchronous_allocations;
        }
        point->active = true;
        ++point->signal;
        point->failed = FAILED(queue->Signal(point->fence.Get(), point->signal));
        s.submitted = true;
        queue->GetTimestampFrequency(&s.frequency);
        s.untracked = previously_untracked || point->failed;
        return !point->failed;
    } catch (...) {
        return false;
    }
}
bool prepare_patch(Calibration12Frame& f, unsigned index, DXGI_FORMAT format, const D3D12_BOX& box,
                   std::uint64_t& allocations) {
    if (box.left >= box.right || box.top >= box.bottom || box.front || box.back != 1 ||
        box.right - box.left > 256 || box.bottom - box.top > 256)
        return false;
    auto& p = f.patches[index];
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = box.right - box.left;
    d.Height = box.bottom - box.top;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes{};
    f.device->GetCopyableFootprints(&d, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    if (index >= 4 && f.tracking[index].enabled)
        bytes = (std::max)(bytes, UINT64(256) * 256 * calibration_pixel_bytes(format));
    if (!p.buffer || p.bytes < bytes) {
        p.buffer.Reset();
        if (!buffer(f.device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, p.buffer))
            return false;
        ++allocations;
        p.bytes = bytes;
    }
    p.footprint = footprint;
    return true;
}
void copy_patch(Calibration12Frame& f, ID3D12GraphicsCommandList* list, unsigned index,
                ID3D12Resource* texture, UINT subresource, const D3D12_BOX& box) {
    auto& p = f.patches[index];
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = p.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = p.footprint;
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = subresource;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    p.used = true;
}
void begin_segment(Calibration12Frame& f, ID3D12GraphicsCommandList* list, unsigned segment) {
    list->EndQuery(f.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, segment * 2);
    f.segments[segment].used = true;
}
void end_segment(Calibration12Frame& f, ID3D12GraphicsCommandList* list, unsigned segment) {
    list->EndQuery(f.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, segment * 2 + 1);
    list->ResolveQueryData(f.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, segment * 2, 2, f.timestamps.Get(),
                           sizeof(UINT64) * segment * 2);
}
} // namespace

std::shared_ptr<Calibration12Frame> calibration12_create(ID3D12Device* device) {
    auto f = std::make_shared<Calibration12Frame>();
    f->device = canonical_d3d12_device(device);
    if (!f->device) return {};
    std::lock_guard execution_lock(calibration12_execution_mutex());
    auto& r = registry();
    std::lock_guard lock(r.mutex);
    std::erase_if(r.frames, [](const auto& item) {
        if (item.use_count() != 1)
            return false;
        std::lock_guard frame_lock(item->mutex);
        return reusable(*item);
    });
    r.frames.push_back(f);
    return f;
}
bool calibration12_begin(Calibration12Frame& f, std::uint64_t* allocations) noexcept {
    std::lock_guard execution_lock(calibration12_execution_mutex());
    std::lock_guard lock(f.mutex);
    if (allocations) {
        *allocations += f.asynchronous_allocations;
        f.asynchronous_allocations = 0;
    }
    if (!reusable(f))
        return false;
    f.invalid = false;
    f.number_target.Reset();
    f.number_gpu.output.Reset();f.number_gpu.exposure.Reset();
    f.failure = {};
    f.capture_counts = {};
    f.support = {}; // reusable() above includes retirement and all GPU fences.
    for (auto& marker : f.debug_markers) { marker.bound=false; marker.output.Reset(); marker.exposure.Reset(); }
    f.search_readbacks = {}; f.searches = {};
    for (auto& p : f.patches)
        p.used = false;
    for (auto& s : f.segments) {
        s.used = s.submitted = s.retired = s.untracked = false;
        s.recording = 0;
        s.frequency = 0;
        for (auto& p : s.points)
            p.active = p.failed = false;
    }
    return true;
}
bool calibration12_numbers(Calibration12Frame& f,ID3D12GraphicsCommandList* list,ID3D12Resource* texture,
    unsigned number,unsigned x,unsigned y,unsigned width,unsigned height,D3D12_RESOURCE_STATES state) noexcept {
    try {
        if(!list||!texture||number<1||number>8||list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return false;
        const auto d=texture->GetDesc();const auto bpp=calibration_pixel_bytes(d.Format);
        if(!texture_supported(d,0)||!bpp||!width||!height||uint64_t(x)+width>d.Width||uint64_t(y)+height>d.Height)return false;
        std::lock_guard execution_lock(calibration12_execution_mutex());
        ComPtr<ID3D12Device> device;list->GetDevice(IID_PPV_ARGS(&device));
        if(!same_d3d12_device(device.Get(),f.device.Get())||!ensure_native_observer(list))return false;
        const auto recording=list_id(list,true);if(!recording)return false;
        std::lock_guard lock(f.mutex);if(f.segments[0].used)return false;
        const unsigned cell=(std::max)(2u,(std::min)(width,height)/240u),w=5*cell+2,h=7*cell+2;
        if(w>width||h>height)return false;
        static constexpr const char* glyphs[]{"00100" "01100" "00100" "00100" "00100" "00100" "01110",
            "01110" "10001" "00001" "00010" "00100" "01000" "11111",
            "11110" "00001" "00001" "01110" "00001" "00001" "11110",
            "00010" "00110" "01010" "10010" "11111" "00010" "00010",
            "11111" "10000" "10000" "11110" "00001" "00001" "11110",
            "01110" "10000" "10000" "11110" "10001" "10001" "01110",
            "11111" "00001" "00010" "00100" "01000" "01000" "01000",
            "01110" "10001" "10001" "01110" "10001" "10001" "01110"};
        if(f.number_gpu.prepare(f.device.Get(),texture)){
            auto& segment=f.segments[0];segment.used=true;segment.recording=recording;f.number_target=texture;
            transition(list,texture,0,state,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if(f.number_gpu.exposure)transition(list,f.number_gpu.exposure.Get(),0,debug_exposure.state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            f.number_gpu.draw(list,x,y,width,height,cell,glyphs[number-1]);
            D3D12_RESOURCE_BARRIER order{};order.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;order.UAV.pResource=texture;list->ResourceBarrier(1,&order);
            if(f.number_gpu.exposure)transition(list,f.number_gpu.exposure.Get(),0,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,debug_exposure.state);
            transition(list,texture,0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,state);return true;
        }
        if(!f.number_upload||f.number_value!=number||f.number_cell!=cell||f.number_format!=d.Format){
            auto desc=d;desc.Width=w;desc.Height=h;desc.MipLevels=desc.DepthOrArraySize=1;
            UINT64 bytes{};f.device->GetCopyableFootprints(&desc,0,1,0,&f.number_footprint,nullptr,nullptr,&bytes);
            f.number_upload.Reset();if(!buffer(f.device.Get(),D3D12_HEAP_TYPE_UPLOAD,bytes,f.number_upload))return false;
            void* data{};D3D12_RANGE empty{};if(FAILED(f.number_upload->Map(0,&empty,&data))){f.number_upload.Reset();return false;}
            for(unsigned yy=0;yy<h;++yy)for(unsigned xx=0;xx<w;++xx){
                const bool light=xx&&yy&&xx<w-1&&yy<h-1&&glyphs[number-1][((yy-1)/cell)*5+(xx-1)/cell]=='1';
                calibration_encode_pattern(static_cast<unsigned char*>(data)+yy*f.number_footprint.Footprint.RowPitch+xx*bpp,d.Format,0,0,0,light?0x1ffffffU:2U);
            }
            f.number_upload->Unmap(0,nullptr);f.number_value=number;f.number_cell=cell;f.number_format=d.Format;
        }
        // Existing calibration recording tags and queue fences own this upload
        // until both GPU completion and list reset/destruction are observed.
        auto& segment=f.segments[0];segment.used=true;segment.recording=recording;f.number_target=texture;
        D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=f.number_upload.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint=f.number_footprint;dst.pResource=texture;dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        transition(list,texture,0,state,D3D12_RESOURCE_STATE_COPY_DEST);
        for(unsigned row=0;row<5;++row)for(unsigned column=0;column<7;++column)
            list->CopyTextureRegion(&dst,x+unsigned(uint64_t(width-w)*(2*column+1)/14),
                y+unsigned(uint64_t(height-h)*(2*row+1)/10),0,&src,nullptr);
        transition(list,texture,0,D3D12_RESOURCE_STATE_COPY_DEST,state);return true;
    }catch(...){return false;}
}
bool calibration12_stamp(Calibration12Frame& f, ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
                         unsigned candidate, unsigned x, unsigned y, D3D12_RESOURCE_STATES state,
                         std::uint64_t& allocations, Calibration12Failure* failure,
                         const CalibrationImageRequestPtr& support, const CalibrationImageInfo& support_info,
                         std::uint32_t marker_code, Calibration12StampMode mode,
                         std::span<const CalibrationMarkerPoint> extra_markers, bool locator) noexcept {
    const unsigned stamp_size = locator ? 72 : 40, pad = locator ? 16 : 0;
    if (failure) *failure = {};
    const bool proof = mode == Calibration12StampMode::source_proof;
    const bool capture_image = proof && begin_calibration_image(support, candidate, support_info);
    const auto reject = [&](const char* stage, HRESULT hr = S_OK) {
        if (failure) *failure = {stage, hr};
        if (capture_image) fail_calibration_image(support, candidate, stage);
        return false;
    };
    try {
        if (!list || !texture || candidate > 1 || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
            return reject("stamp_arguments");
        ComPtr<ID3D12Device> list_device, texture_device;
        auto hr = list->GetDevice(IID_PPV_ARGS(&list_device));
        if (FAILED(hr)) return reject("stamp_list_device", hr);
        hr = texture->GetDevice(IID_PPV_ARGS(&texture_device));
        if (FAILED(hr)) return reject("stamp_texture_device", hr);
        if (!same_d3d12_device(list_device.Get(), f.device.Get()) ||
            !same_d3d12_device(texture_device.Get(), f.device.Get()))
            return reject("stamp_device_mismatch");
        // Install post-Execute observation before recording any marker commands.
        if (!ensure_native_observer(list)) return reject("observer_install");
        const auto recording = list_id(list, true);
        if (!recording)
            return reject("recording_identity");
        std::lock_guard lock(f.mutex);
        const auto d = texture->GetDesc();
        if (!texture_supported(d, 0)) return reject("stamp_texture_format_or_layout");
        if (x < pad || y < pad || UINT64(x) + 40 + pad > d.Width || UINT64(y) + 40 + pad > d.Height)
            return reject("stamp_bounds");
        for (const auto& p : extra_markers)
            if (p.x < pad || p.y < pad || UINT64(p.x) + 40 + pad > d.Width || UINT64(p.y) + 40 + pad > d.Height)
                return reject("stamp_bounds");
        if (extra_markers.size() >= calibration_placement_count) return reject("stamp_marker_limit");
        auto normalize_markers = [&] {
            auto& gpu = f.debug_markers[candidate];
            if (!gpu.prepare(f.device.Get(), texture, allocations)) return;
            transition(list, texture, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(list, debug_exposure.texture, 0, debug_exposure.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            gpu.draw(list, candidate, x, y, marker_code, locator);
            for (const auto& marker : extra_markers) gpu.draw(list, candidate, marker.x, marker.y, marker.code, locator);
            transition(list, texture, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            transition(list, debug_exposure.texture, 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, debug_exposure.state);
        };
        std::array<std::uint32_t, calibration_placement_count> stamp_codes{};
        stamp_codes[0] = marker_code;
        for (unsigned i = 0; i < extra_markers.size(); ++i) stamp_codes[i + 1] = extra_markers[i].code;
        if (mode == Calibration12StampMode::refresh) {
            if (!f.segments[candidate].used || !f.markers[candidate] || f.marker_formats[candidate] != d.Format ||
                f.stamp_codes[candidate] != stamp_codes || f.marker_locators[candidate] != locator) return reject("refresh_source_changed");
            Segment* lifetime{};
            for (auto& segment : f.segments)
                if (segment.used && !segment.retired && segment.recording == recording) { lifetime = &segment; break; }
            if (!lifetime) for (unsigned i = 4; i < f.segments.size(); ++i)
                if (!f.segments[i].used) { lifetime = &f.segments[i]; break; }
            if (!lifetime) return reject("refresh_recording_limit");
            lifetime->used = true; lifetime->recording = recording;
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = texture; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = f.markers[candidate].Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = f.marker_footprints[candidate];
            transition(list, texture, 0, state, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_BOX marker_box{0, 0, 0, stamp_size, stamp_size, 1};
            list->CopyTextureRegion(&dst, x-pad, y-pad, 0, &src, &marker_box);
            for (unsigned i = 0; i < extra_markers.size(); ++i) {
                marker_box.top = (i + 1) * stamp_size; marker_box.bottom = (i + 2) * stamp_size;
                list->CopyTextureRegion(&dst, extra_markers[i].x-pad, extra_markers[i].y-pad, 0, &src, &marker_box);
            }
            normalize_markers();
            transition(list, texture, 0, D3D12_RESOURCE_STATE_COPY_DEST, state);
            return true; // Keep the first source proof and support image intact.
        }
        if (f.segments[candidate].used) return reject("stamp_already_recorded");
        if (proof && !initialize(f, allocations)) return reject("stamp_query_buffers");
        const D3D12_BOX box{x, y, 0, x + marker_size, y + marker_size, 1};
        if (proof && (!prepare_patch(f, candidate * 2, d.Format, box, allocations) ||
            !prepare_patch(f, candidate * 2 + 1, d.Format, box, allocations)))
            return reject("stamp_readback_buffers");
        if (f.marker_formats[candidate] != d.Format || f.stamp_codes[candidate] != stamp_codes || f.marker_locators[candidate] != locator) {
            f.markers[candidate].Reset();
            f.marker_formats[candidate] = d.Format;
            f.marker_codes[candidate] = marker_code;
            f.stamp_codes[candidate] = stamp_codes;
            f.marker_locators[candidate] = locator;
        }
        auto& footprint = f.marker_footprints[candidate];
        if (!f.markers[candidate]) {
            auto marker_desc = d;
            marker_desc.Width = stamp_size; marker_desc.Height = stamp_size * calibration_placement_count;
            marker_desc.DepthOrArraySize = marker_desc.MipLevels = 1;
            UINT64 bytes{};
            f.device->GetCopyableFootprints(&marker_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
            if (!buffer(f.device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, f.markers[candidate]))
                return reject("marker_upload_buffer");
            ++allocations;
            void* data{};
            const D3D12_RANGE empty{0, 0};
            hr = f.markers[candidate]->Map(0, &empty, &data);
            if (FAILED(hr)) {
                f.markers[candidate].Reset();
                return reject("marker_upload_map", hr);
            }
            const auto bpp = calibration_pixel_bytes(d.Format);
            for (unsigned yy = 0; yy < stamp_size * (1 + extra_markers.size()); ++yy)
                for (unsigned xx = 0; xx < stamp_size; ++xx)
                    calibration_encode_locator(static_cast<unsigned char*>(data) +
                                                  yy * footprint.Footprint.RowPitch + xx * bpp,
                                              d.Format, candidate, xx, yy % stamp_size, stamp_codes[yy / stamp_size], locator);
            f.markers[candidate]->Unmap(0, nullptr);
        }
        // Marker-only recordings retain exactly the same queue/recording
        // lifetime protection, but allocate no queries or readback buffers.
        if (proof) begin_segment(f, list, candidate);
        else f.segments[candidate].used = true;
        f.segments[candidate].recording = recording;
        if (proof) {
            transition(list, texture, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_patch(f, list, candidate * 2, texture, 0, box);
        }
        transition(list, texture, 0, proof ? D3D12_RESOURCE_STATE_COPY_SOURCE : state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = texture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = f.markers[candidate].Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        D3D12_BOX marker_box{0, 0, 0, stamp_size, stamp_size, 1};
        list->CopyTextureRegion(&dst, x-pad, y-pad, 0, &src, &marker_box);
        for (unsigned i = 0; i < extra_markers.size(); ++i) {
            marker_box.top = (i + 1) * stamp_size; marker_box.bottom = (i + 2) * stamp_size;
            list->CopyTextureRegion(&dst, extra_markers[i].x-pad, extra_markers[i].y-pad, 0, &src, &marker_box);
        }
        normalize_markers();
        if (proof) {
            transition(list, texture, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy_patch(f, list, candidate * 2 + 1, texture, 0, box);
            if (capture_image) support_copy(f, list, texture, 0, candidate, support);
            transition(list, texture, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
            end_segment(f, list, candidate);
        } else transition(list, texture, 0, D3D12_RESOURCE_STATE_COPY_DEST, state);
        return true;
    } catch (...) {
        return reject("stamp_exception", E_FAIL);
    }
}
bool calibration12_capture(Calibration12Frame& f, ID3D12CommandQueue* queue, ID3D12Resource* texture,
                           unsigned eye, unsigned slice, D3D12_RESOURCE_STATES state,
                           std::span<const D3D12_BOX> boxes, std::uint64_t& allocations,
                           Calibration12Failure* failure, const CalibrationImageRequestPtr& support,
                           const CalibrationImageInfo& support_info, std::span<const std::uint32_t> codes,
                           std::span<const unsigned> mirrors, const CalibrationSearchPtr& search,
                           std::span<const CalibrationTrackingPatch> tracking) noexcept {
    if (failure) *failure = {};
    const bool capture_image = begin_calibration_image(support, 2 + eye, support_info);
    const auto reject = [&](const char* stage, HRESULT hr = S_OK) {
        if (search && !search->started) search->ready = true;
        if (failure) *failure = {stage, hr};
        if (capture_image) fail_calibration_image(support, 2 + eye, stage);
        return false;
    };
    if (!queue || !texture || eye > 1 || boxes.empty() || boxes.size() > calibration_box_count || boxes.size() % 4 ||
        (!codes.empty() && codes.size() != boxes.size()) || (!mirrors.empty() && mirrors.size() != boxes.size()) ||
        (!tracking.empty() && tracking.size() != boxes.size()) ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return reject("capture_arguments");
    std::lock_guard lock(f.mutex);
    const auto d = texture->GetDesc();
    if (!texture_supported(d, slice)) return reject("capture_texture_format_or_layout");
    if (!initialize(f, allocations)) return reject("capture_query_buffers");
    ComPtr<ID3D12Device> device;
    auto hr = queue->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return reject("capture_queue_device", hr);
    if (!same_d3d12_device(device.Get(), f.device.Get())) return reject("capture_queue_device_mismatch");
    device.Reset();
    hr = texture->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return reject("capture_texture_device", hr);
    if (!same_d3d12_device(device.Get(), f.device.Get())) return reject("capture_texture_device_mismatch");
    for (unsigned c = 0; c < boxes.size(); ++c) {
        if (boxes[c].right > d.Width || boxes[c].bottom > d.Height)
            return reject("capture_bounds");
        const auto index = calibration_patch_index(c, eye);
        f.patch_codes[index] = codes.empty() ? f.marker_codes[c % 2] : codes[c];
        f.patch_mirrors[index] = mirrors.empty() ? 15U : mirrors[c];
        f.tracking[index] = tracking.empty() ? CalibrationTrackingPatch{} : tracking[c];
        if (!prepare_patch(f, index, d.Format, boxes[c], allocations))
            return reject("capture_readback_buffers");
    }
    f.capture_counts[eye] = unsigned(boxes.size());
    auto& allocator = f.allocators[eye];
    auto& list = f.lists[eye];
    if (!allocator) {
        hr = f.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (FAILED(hr)) return reject("capture_allocator_create", hr);
        ++allocations;
    }
    hr = allocator->Reset();
    if (FAILED(hr)) return reject("capture_allocator_reset", hr);
    // Own lists are not game recordings; suppress observer callbacks while
    // submitting them under this frame lock.
    struct Scope {
        Scope() {
            internal_work = true;
        }
        ~Scope() {
            internal_work = false;
        }
    } scope;
    if (!list) {
        hr = f.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&list));
        if (FAILED(hr)) return reject("capture_list_create", hr);
        ++allocations;
    } else {
        hr = list->Reset(allocator.Get(), nullptr);
        if (FAILED(hr)) return reject("capture_list_reset", hr);
    }
    const auto subresource = slice * d.MipLevels;
    begin_segment(f, list.Get(), 2 + eye);
    transition(list.Get(), texture, subresource, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (unsigned c = 0; c < boxes.size(); ++c)
        copy_patch(f, list.Get(), calibration_patch_index(c, eye), texture, subresource, boxes[c]);
    if (capture_image) support_copy(f, list.Get(), texture, subresource, 2 + eye, support);
    search_copy(f, list.Get(), texture, subresource, eye, search, support_info.bounds);
    transition(list.Get(), texture, subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    end_segment(f, list.Get(), 2 + eye);
    hr = list->Close();
    if (FAILED(hr)) {
        f.invalid = true;
        f.segments[2 + eye].retired = true;
        return reject("capture_list_close", hr);
    }
    auto& segment = f.segments[2 + eye];
    segment.retired = true;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (!signal(f, segment, queue)) {
        f.invalid = true;
        return reject("capture_fence_signal");
    }
    return true;
}
void calibration12_submitted(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list) noexcept {
    if (internal_work || !queue || !list)
        return;
    std::lock_guard execution_lock(calibration12_execution_mutex());
    const auto id = list_id(list, false);
    if (!id)
        return;
    auto& r = registry();
    std::lock_guard registry_lock(r.mutex);
    for (const auto& f : r.frames) {
        std::lock_guard lock(f->mutex);
        for (auto& s : f->segments)
            if (s.used && !s.retired && s.recording == id) {
                if (!signal(*f, s, queue)) {
                    f->invalid = true;
                    f->failure = {"source_fence_signal"};
                }
            }
    }
}
void calibration12_retired(ID3D12GraphicsCommandList* list) noexcept {
    if (list && !internal_work)
        retire(list_id(list, false));
}
bool calibration12_tagged(ID3D12GraphicsCommandList* list) noexcept {
    return list && list_id(list, false) != 0;
}
bool calibration12_internal_work() noexcept {
    return internal_work;
}
Calibration12InternalWork::Calibration12InternalWork() noexcept : previous_(internal_work) { internal_work = true; }
Calibration12InternalWork::~Calibration12InternalWork() { internal_work = previous_; }
std::recursive_mutex& calibration12_execution_mutex() noexcept {
    static auto* mutex = new std::recursive_mutex;
    return *mutex;
}
Calibration12Readback calibration12_poll(Calibration12Frame& f, bool source_only, unsigned source_mask) noexcept {
    std::lock_guard execution_lock(calibration12_execution_mutex());
    std::lock_guard lock(f.mutex);
    Calibration12Readback out;
    out.allocations = f.asynchronous_allocations;
    f.asynchronous_allocations = 0;
    const auto device_status = f.device->GetDeviceRemovedReason();
    if (FAILED(device_status)) {
        for (auto& search : f.searches) if (search && !search->started) search->ready = true;
        out.ready = out.reusable = true;
        out.failure = {"device_removed", device_status};
        return out;
    }
    out.reusable = reusable(f);
    // Until Reset/destruction, the game may resubmit this recording and write
    // these buffers again. Do not map them merely because its first use ended.
    if (!out.reusable)
        return out;
    for (const auto& s : f.segments)
        if (!completed(s))
            return out;
    out.ready = true;
    support_poll(f); // Preserve evidence even when marker classification fails.
    search_poll(f);
    out.valid = !f.invalid && SUCCEEDED(f.device->GetDeviceRemovedReason()) &&
        (source_only || (f.capture_counts[0] && f.capture_counts[1]));
    out.failure = f.failure;
    if (!source_only && (!f.capture_counts[0] || !f.capture_counts[1]) && !strcmp(out.failure.stage, "none"))
        out.failure = {"readback_patch_not_recorded"};
    for (unsigned i = 0; i < (source_only ? 4U : unsigned(f.patches.size())); ++i) {
        if (source_only && !(source_mask & (1U << (i / 2)))) continue;
        if (i >= 4 && (i - 4) / 8 >= f.capture_counts[((i - 4) % 4) / 2] / 4) continue;
        auto& p = f.patches[i];
        if (!p.used) {
            out.valid = false;
            if (!strcmp(out.failure.stage, "none")) out.failure = {"readback_patch_not_recorded"};
            continue;
        }
        const auto& d = p.footprint.Footprint;
        void* data{};
        const D3D12_RANGE range{0, static_cast<SIZE_T>(p.bytes)};
        const auto hr = p.buffer->Map(0, &range, &data);
        if (FAILED(hr)) {
            out.valid = false;
            out.failure = {"readback_map", hr};
            continue;
        }
        const auto candidate = i < 4 ? i / 2 : (i - 4) % 2;
        if (i >= 4 && f.tracking[i].enabled) {
            out.tracking_inputs[i]=calibration_tracking_copy(data,d.RowPitch,d.Format,f.tracking[i]);
            if (!out.tracking_inputs[i]) { out.valid=false; out.failure={"tracking_cpu_copy_failed"}; }
        } else out.scores[i] = calibration_pattern_score(data, d.RowPitch, d.Width, d.Height, d.Format, candidate, i >= 4,
            i < 4 ? f.marker_codes[candidate] : f.patch_codes[i], i < 4 ? 1U : f.patch_mirrors[i]);
        const D3D12_RANGE empty{0, 0};
        p.buffer->Unmap(0, &empty);
    }
    out.timing_valid = !source_only;
    for (unsigned i = 0; i < 4; ++i) {
        const auto& s = f.segments[i];
        if (!s.used || !s.submitted || !s.frequency)
            out.timing_valid = false;
        if (std::count_if(s.points.begin(), s.points.end(), [](const auto& p) { return p.active; }) > 1)
            out.timing_valid = false;
    }
    if (out.timing_valid) {
        void* data{};
        const D3D12_RANGE range{0, sizeof(UINT64) * 8};
        if (FAILED(f.timestamps->Map(0, &range, &data)))
            out.timing_valid = false;
        else {
            const auto* times = static_cast<const UINT64*>(data);
            for (unsigned i = 0; i < 4; ++i) {
                if (times[i * 2 + 1] < times[i * 2])
                    out.timing_valid = false;
                else
                    out.gpu_us +=
                        double(times[i * 2 + 1] - times[i * 2]) * 1e6 / double(f.segments[i].frequency);
            }
            const D3D12_RANGE empty{0, 0};
            f.timestamps->Unmap(0, &empty);
        }
    }
    return out;
}
} // namespace cheeky::foveated_dlss
