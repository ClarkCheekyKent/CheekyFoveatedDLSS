#include "eye_identity_gpu.hpp"

#include "d3d_shaders.hpp"
#include "eye_calibration_d3d12.hpp"
#include "eye_identity_ledger.hpp"
#include "gaze_foveation.hpp"
#include "runtime.hpp"
#include "settings.hpp"

#include <Windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace cheeky::foveated_dlss {
using Microsoft::WRL::ComPtr;
namespace {
// Private data follows the native list through forwarding wrappers.
constexpr GUID eyeid_list_token_guid{0x7c3f61a2, 0x15d4, 0x4e0b, {0x9b, 0x2e, 0x5a, 0x80, 0x3c, 0x6d, 0x11, 0xf7}};

enum Slot : unsigned { slot_depth_a, slot_depth_b, slot_grad_a, slot_grad_b, slot_luma_a, slot_luma_b,
    slot_mv_a, slot_mv_b, slot_sub_0, slot_sub_1, slot_count };
enum Block : unsigned { block_depth_a, block_depth_b, block_disparity, block_grad_a, block_grad_b, block_luma_a,
    block_luma_b, block_mv_a, block_mv_b, block_vote, block_sub_0, block_sub_1, block_ncc, block_count };
enum Pipe : unsigned { pipe_depth, pipe_disparity, pipe_gradient, pipe_luma, pipe_mv_sample, pipe_mv_vote, pipe_ncc,
    pipe_count };
// Readback regions: disparity, gradient A/B/eye 0/eye 1, votes, thumbnail
// match sums.
enum Region : unsigned { region_disparity, region_grad_a, region_grad_b, region_sub_0, region_sub_1, region_votes,
    region_ncc, region_count };
// Signals whose passes are timed separately.
enum Signal : unsigned { signal_depth, signal_thumbnail, signal_motion, signal_count };

constexpr unsigned descriptors_per_block = 8U; // t0, t1, u0..u5
constexpr unsigned max_tiles = (eye_identity_depth_width / 16U) * (eye_identity_depth_width / 8U);
constexpr UINT64 depth_bytes = UINT64{eye_identity_depth_width} * eye_identity_depth_width * 4U;
constexpr UINT64 disparity_bytes = (2ULL + UINT64{max_tiles} * eye_identity_disparity_stride) * 4U;
constexpr UINT64 grad_bytes = UINT64{eye_identity_gradient_width} * eye_identity_gradient_width * 4U;
constexpr UINT64 samples_bytes = UINT64{eye_identity_vote_points} * 16U;
constexpr UINT64 votes_bytes = (UINT64{eye_identity_vote_points} + 4U) * 4U;
constexpr unsigned ncc_pairs = 4U, ncc_offsets = 25U;
constexpr UINT64 ncc_bytes = (4ULL + ncc_pairs * ncc_offsets * 6ULL) * 4U;
// The motion vector vote keeps luminance at 1/4 of the output per axis.
constexpr unsigned luma_scale = 4U;
constexpr UINT64 align256(UINT64 v) { return (v + 255U) & ~UINT64{255U}; }
constexpr std::array<UINT64, region_count> region_offset{0U, align256(disparity_bytes),
    align256(disparity_bytes) + grad_bytes, align256(disparity_bytes) + 2U * grad_bytes,
    align256(disparity_bytes) + 3U * grad_bytes, align256(disparity_bytes) + 4U * grad_bytes,
    align256(align256(disparity_bytes) + 4U * grad_bytes + votes_bytes)};
// Timestamp pairs for the recorded passes of one cycle follow the results.
constexpr unsigned max_spans = 16U;
constexpr UINT64 timestamp_offset = align256(region_offset[region_ncc] + ncc_bytes);
constexpr UINT64 readback_bytes = timestamp_offset + max_spans * 16U;

struct Capture {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
};

struct Device12 {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    std::array<ComPtr<ID3D12PipelineState>, pipe_count> pipes;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT increment{};
    std::array<ComPtr<ID3D12Resource>, 2> depth, samples, luma;
    std::array<unsigned, 2> luma_width{}, luma_height{};
    std::array<ComPtr<ID3D12Resource>, 4> grad;
    ComPtr<ID3D12Resource> disparity, votes, ncc, stamps, readback;
    std::array<Capture, 2> captures;
    ComPtr<ID3D12QueryHeap> timestamps; // optional: GPU cost only
    UINT64 base_bytes{};
    bool ok{};
    // Pipelines are created on a thread of their own (about 100 ms on the
    // first use); the device is used once this reads ready.
    std::atomic<int> state{0}; // 0 creating, 1 ready, 2 failed
};

struct Job {
    ComPtr<ID3D12GraphicsCommandList> list;
    std::uint64_t token{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
    Device12* device{};
    Region region{};
    std::vector<unsigned> spans; // timestamp pairs recorded in this list
    bool readback{true}; // false: only keeps private resources busy until done
    std::uint64_t cycle{}, created_ms{}, submitted_ms{};
};

struct Cycle {
    std::uint64_t id{}, started_ms{};
    Device12* device{};
    DlssViewId view_a{}, view_b{};
    int assigned_a{-1}, assigned_b{-1};
    bool calibrated{}, finalized{true};
    unsigned spans{}, spans_read{};
    std::uint64_t gpu_ns{};
    unsigned depth_height{}, tiles{};
    std::array<unsigned, 4> grad_height{};
    std::array<unsigned, 2> out_width{}, out_height{};
    std::array<bool, region_count> recorded{}, done{};
    std::vector<float> disparity;
    std::array<std::vector<float>, 4> grads;
    std::vector<float> ncc;
    std::array<unsigned, max_spans> span_signal{};
    std::array<std::uint64_t, signal_count> signal_gpu_ns{}, signal_record_ns{};
    std::vector<std::uint32_t> votes;
};

std::mutex mutex;
std::vector<std::unique_ptr<Device12>> devices;
std::vector<Job> jobs;
EyeIdentityGpuSchedule schedule;
Cycle cycle;
std::uint64_t next_token{};
EyeIdentityGpuCost& cost = eye_identity_gpu_costs[0];

// No failure or re-entry may reach the game. The first error turns the D3D12
// passes off for the rest of the process, and a call made from inside this
// module (our own Reset or ExecuteCommandLists seen by the observer) returns
// at once instead of locking the mutex a second time.
std::atomic<bool> disabled{};
thread_local bool inside{};
struct Entry {
    bool ok{};
    Entry() noexcept : ok(!inside && !disabled.load(std::memory_order_relaxed)) { if (ok) inside = true; }
    ~Entry() { if (ok) inside = false; }
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;
};
void disable(const char* reason, HRESULT hr = S_OK) noexcept {
    if (disabled.exchange(true)) return;
    trace_event("EYEID GPU D3D12 disabled reason=%s hr=0x%08X", reason, static_cast<unsigned>(hr));
}
bool device_lost(ID3D12Device* device) noexcept {
    const auto hr = device ? device->GetDeviceRemovedReason() : S_OK;
    if (SUCCEEDED(hr)) return false;
    disable("device_removed", hr);
    return true;
}

std::uint64_t now_ns() {
    static const auto frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return frequency > 0 ? static_cast<std::uint64_t>(static_cast<double>(t.QuadPart) * 1e9 / static_cast<double>(frequency)) : 0U;
}

std::uint64_t list_token(ID3D12CommandList* list, bool create) {
    std::uint64_t token{};
    UINT size = sizeof(token);
    if (SUCCEEDED(list->GetPrivateData(eyeid_list_token_guid, &size, &token)) && size == sizeof(token) && token)
        return token;
    if (!create) return 0U;
    token = ++next_token;
    return SUCCEEDED(list->SetPrivateData(eyeid_list_token_guid, sizeof(token), &token)) ? token : 0U;
}

bool make_buffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type, ComPtr<ID3D12Resource>& out) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1U;
    desc.SampleDesc.Count = 1U;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    // Default buffers start in COMMON and are promoted to UAV on first use.
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&out)));
}

bool make_luma(Device12& d, unsigned index, unsigned width, unsigned height) {
    if (d.luma[index] && d.luma_width[index] == width && d.luma_height[index] == height) return true;
    d.luma[index].Reset();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width; desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1U;
    desc.SampleDesc.Count = 1U;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    // Simultaneous access lets the texture be promoted to UAV and decay like a
    // buffer, so it never needs a tracked transition across command lists.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (FAILED(d.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&d.luma[index])))) return false;
    d.luma_width[index] = width; d.luma_height[index] = height;
    cost.private_bytes.store(d.base_bytes + 4ULL * (UINT64{d.luma_width[0]} * d.luma_height[0] +
        UINT64{d.luma_width[1]} * d.luma_height[1]), std::memory_order_relaxed);
    return true;
}

bool create_device_objects(Device12& d) {
    auto* device = d.device.Get();
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2U;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 6U;
    ranges[1].OffsetInDescriptorsFromTableStart = 2U;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2U, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0U, 0U, 16U};
    D3D12_ROOT_SIGNATURE_DESC rd{};
    rd.NumParameters = 2U; rd.pParameters = params;
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&d.root))))
        return false;
    const std::array<d3d_shaders::ShaderBytecode, pipe_count> code{d3d_shaders::eyeid_depth,
        d3d_shaders::eyeid_disparity, d3d_shaders::eyeid_gradient, d3d_shaders::eyeid_luma,
        d3d_shaders::eyeid_mv_sample, d3d_shaders::eyeid_mv_vote, d3d_shaders::eyeid_ncc};
    for (unsigned i = 0; i < pipe_count; ++i) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = d.root.Get();
        pd.CS = {code[i].data, code[i].size};
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&d.pipes[i])))) return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = block_count * descriptors_per_block;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&d.heap)))) return false;
    d.increment = device->GetDescriptorHandleIncrementSize(hd.Type);
    bool ok = make_buffer(device, depth_bytes, D3D12_HEAP_TYPE_DEFAULT, d.depth[0]) &&
        make_buffer(device, depth_bytes, D3D12_HEAP_TYPE_DEFAULT, d.depth[1]) &&
        make_buffer(device, samples_bytes, D3D12_HEAP_TYPE_DEFAULT, d.samples[0]) &&
        make_buffer(device, samples_bytes, D3D12_HEAP_TYPE_DEFAULT, d.samples[1]) &&
        make_buffer(device, disparity_bytes, D3D12_HEAP_TYPE_DEFAULT, d.disparity) &&
        make_buffer(device, votes_bytes, D3D12_HEAP_TYPE_DEFAULT, d.votes) &&
        make_buffer(device, ncc_bytes, D3D12_HEAP_TYPE_DEFAULT, d.ncc) &&
        make_buffer(device, 64U, D3D12_HEAP_TYPE_DEFAULT, d.stamps) &&
        make_buffer(device, readback_bytes, D3D12_HEAP_TYPE_READBACK, d.readback);
    for (auto& g : d.grad) ok = ok && make_buffer(device, grad_bytes, D3D12_HEAP_TYPE_DEFAULT, g);
    if (!ok) return false;
    d.ok = true;
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = max_spans * 2U;
    if (FAILED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&d.timestamps)))) d.timestamps.Reset();
    d.base_bytes = 2U * depth_bytes + 2U * samples_bytes + disparity_bytes + votes_bytes + ncc_bytes + 64U + readback_bytes +
        4U * grad_bytes;
    cost.private_bytes.store(d.base_bytes, std::memory_order_relaxed);
    return true;
}

struct DeviceStart { Device12* d; HMODULE module; };
DWORD WINAPI create_device_thread(void* parameter) {
    const std::unique_ptr<DeviceStart> start(static_cast<DeviceStart*>(parameter));
    const auto begin = now_ns();
    bool ok{};
    try { ok = create_device_objects(*start->d); } catch (...) { ok = false; }
    start->d->state.store(ok ? 1 : 2, std::memory_order_release);
    if (ok) trace_event("EYEID GPU D3D12 ready device=%p setup_ms=%.1f (own thread)", start->d->device.Get(),
        static_cast<double>(now_ns() - begin) / 1e6);
    else trace_event("EYEID GPU D3D12 setup failed device=%p", start->d->device.Get());
    const HMODULE module = start->module;
    if (module) FreeLibraryAndExitThread(module, 0U);
    return 0U;
}

// The device's objects once they are ready; null while they are still being
// created (the first call starts that) or when creation failed.
Device12* device_for(ID3D12Device* device) {
    for (auto& d : devices)
        if (d->device.Get() == device) return d->state.load(std::memory_order_acquire) == 1 ? d.get() : nullptr;
    if (devices.size() >= 4U) return nullptr;
    auto created = std::make_unique<Device12>();
    created->device = device;
    auto* d = created.get();
    devices.push_back(std::move(created));
    // The thread holds a reference on this module so it cannot be unloaded
    // under it; devices are never removed, so d stays valid.
    HMODULE module{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&create_device_thread), &module);
    auto* start = new DeviceStart{d, module};
    if (const HANDLE thread = CreateThread(nullptr, 0U, &create_device_thread, start, 0U, nullptr)) {
        CloseHandle(thread);
        return nullptr;
    }
    delete start;
    if (module) FreeLibrary(module);
    const bool ok = create_device_objects(*d);
    d->state.store(ok ? 1 : 2, std::memory_order_release);
    return ok ? d : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE descriptor(Device12& d, Block block, unsigned index) {
    auto handle = d.heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(block * descriptors_per_block + index) * d.increment;
    return handle;
}

DXGI_FORMAT depth_srv_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
DXGI_FORMAT color_srv_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return format;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
DXGI_FORMAT motion_srv_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_UNORM:
        return format;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool usable_texture(ID3D12Resource* r, unsigned x, unsigned y, unsigned w, unsigned h) {
    if (!r || !w || !h) return false;
    const auto desc = r->GetDesc();
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1U &&
        !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && x <= desc.Width && w <= desc.Width - x &&
        y <= desc.Height && h <= desc.Height - y;
}

void write_srv(Device12& d, Block block, unsigned index, ID3D12Resource* resource, DXGI_FORMAT format,
    unsigned slice = 0U) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = resource ? format : DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2DArray.MipLevels = 1U;
    sd.Texture2DArray.FirstArraySlice = slice;
    sd.Texture2DArray.ArraySize = 1U;
    d.device->CreateShaderResourceView(resource, &sd, descriptor(d, block, index));
}
void write_uav_buffer(Device12& d, Block block, unsigned u, ID3D12Resource* buffer, UINT elements, UINT stride) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = elements;
    ud.Buffer.StructureByteStride = stride;
    d.device->CreateUnorderedAccessView(buffer, nullptr, &ud, descriptor(d, block, 2U + u));
}
void write_uav_texture(Device12& d, Block block, unsigned u, ID3D12Resource* texture) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d.device->CreateUnorderedAccessView(texture, nullptr, &ud, descriptor(d, block, 2U + u));
}
// Every descriptor of a block is written, unused ones as null views.
void clear_block(Device12& d, Block block) {
    write_srv(d, block, 0U, nullptr, DXGI_FORMAT_R32_FLOAT);
    write_srv(d, block, 1U, nullptr, DXGI_FORMAT_R32_FLOAT);
    for (unsigned u = 0; u < 6U; ++u) write_uav_buffer(d, block, u, nullptr, 1U, 4U);
}
void write_stamps(Device12& d, Block block) { write_uav_buffer(d, block, 1U, d.stamps.Get(), 16U, 4U); }

void bind(ID3D12GraphicsCommandList* list, Device12& d, Pipe pipe, Block block, const void* constants,
    UINT dwords) {
    ID3D12DescriptorHeap* heaps[]{d.heap.Get()};
    list->SetDescriptorHeaps(1U, heaps);
    list->SetComputeRootSignature(d.root.Get());
    list->SetPipelineState(d.pipes[pipe].Get());
    auto gpu = d.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(block * descriptors_per_block) * d.increment;
    list->SetComputeRootDescriptorTable(0U, gpu);
    list->SetComputeRoot32BitConstants(1U, dwords, constants, 0U);
}
void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1U, &b);
}
void uav_barrier(ID3D12GraphicsCommandList* list) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1U, &b);
}
void copy_out(ID3D12GraphicsCommandList* list, Device12& d, ID3D12Resource* source, Region region, UINT64 bytes) {
    uav_barrier(list);
    transition(list, source, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(d.readback.Get(), region_offset[region], source, 0U, bytes);
    transition(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}
void add_job(ID3D12GraphicsCommandList* list, Device12& d, Region region, std::uint64_t now) {
    Job job{};
    job.list = list;
    job.token = list_token(list, true);
    job.device = &d;
    job.region = region;
    job.cycle = cycle.id;
    job.created_ms = now;
    jobs.push_back(std::move(job));
    cycle.recorded[region] = true;
}

// GPU cost: a timestamp before and after the passes recorded by one call,
// resolved into the readback buffer and read when the list completes.
unsigned begin_span(ID3D12GraphicsCommandList* list, Device12& d, Signal signal) {
    if (!d.timestamps || cycle.spans >= max_spans) return UINT32_MAX;
    const auto span = cycle.spans++;
    cycle.span_signal[span] = signal;
    list->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, span * 2U);
    return span;
}
void end_span(ID3D12GraphicsCommandList* list, Device12& d, unsigned span) {
    if (span == UINT32_MAX) return;
    list->EndQuery(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, span * 2U + 1U);
    list->ResolveQueryData(d.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, span * 2U, 2U, d.readback.Get(),
        timestamp_offset + span * 16ULL);
}
void read_spans_locked(Job& job) {
    if (job.spans.empty() || job.cycle != cycle.id || !job.queue) return;
    UINT64 frequency{};
    if (FAILED(job.queue->GetTimestampFrequency(&frequency)) || !frequency) return;
    const D3D12_RANGE range{static_cast<SIZE_T>(timestamp_offset), static_cast<SIZE_T>(timestamp_offset + max_spans * 16U)};
    void* mapped{};
    if (FAILED(job.device->readback->Map(0U, &range, &mapped)) || !mapped) return;
    for (const auto span : job.spans) {
        std::uint64_t t[2]{};
        std::memcpy(t, static_cast<const std::byte*>(mapped) + timestamp_offset + span * 16ULL, sizeof(t));
        if (t[1] <= t[0]) continue;
        const auto ns = static_cast<std::uint64_t>(static_cast<double>(t[1] - t[0]) * 1e9 / static_cast<double>(frequency));
        cycle.gpu_ns += ns;
        cycle.signal_gpu_ns[cycle.span_signal[span]] += ns;
        ++cycle.spans_read;
    }
    const D3D12_RANGE none{0U, 0U};
    job.device->readback->Unmap(0U, &none);
}
void attach_spans(ID3D12GraphicsCommandList* list, const std::vector<unsigned>& spans) {
    const auto token = list_token(list, false);
    for (auto& job : jobs)
        if (!job.queue && job.list && (job.list.Get() == list || (token && job.token == token))) {
            for (const auto span : spans) if (span != UINT32_MAX) job.spans.push_back(span);
            return;
        }
}
// Times one signal's passes in a list: GPU timestamps around them and the CPU
// time spent recording them.
struct SignalScope {
    ID3D12GraphicsCommandList* list;
    Device12& d;
    Signal signal;
    std::vector<unsigned>& spans;
    unsigned span;
    std::uint64_t start;
    SignalScope(ID3D12GraphicsCommandList* l, Device12& device, Signal s, std::vector<unsigned>& out)
        : list(l), d(device), signal(s), spans(out), span(begin_span(l, device, s)), start(now_ns()) {}
    ~SignalScope() {
        end_span(list, d, span);
        spans.push_back(span);
        cycle.signal_record_ns[signal] += now_ns() - start;
    }
    SignalScope(const SignalScope&) = delete;
    SignalScope& operator=(const SignalScope&) = delete;
};

// Every recording is tracked until its list completes, so no later cycle
// rewrites descriptors or buffers that a list in flight still uses.
void track(ID3D12GraphicsCommandList* list, Device12& d, std::uint64_t now) {
    const auto token = list_token(list, true);
    for (const auto& job : jobs)
        if (!job.queue && job.list && (job.list.Get() == list || (token && job.token == token))) return;
    Job job{};
    job.list = list;
    job.token = token;
    job.device = &d;
    job.readback = false;
    job.cycle = cycle.id;
    job.created_ms = now;
    jobs.push_back(std::move(job));
}

std::uint32_t stamp() { return static_cast<std::uint32_t>(cycle.id); }

void record_depth(ID3D12GraphicsCommandList* list, Device12& d, const EyeIdentityGpuEvaluation12& e, unsigned index,
    std::uint64_t now, std::vector<unsigned>& spans) {
    const auto format = e.depth ? depth_srv_format(e.depth->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
    const auto height = eye_identity_thumb_height(e.render_width, e.render_height, eye_identity_depth_width, 8U);
    if (format == DXGI_FORMAT_UNKNOWN || !height || !usable_texture(e.depth, e.depth_x, e.depth_y, e.render_width, e.render_height))
        return;
    if (index == 0U) cycle.depth_height = height;
    else if (cycle.depth_height != height) return;
    SignalScope scope(list, d, signal_depth, spans);
    const auto block = index ? block_depth_b : block_depth_a;
    clear_block(d, block);
    write_srv(d, block, 0U, e.depth, format);
    write_uav_buffer(d, block, 0U, d.depth[index].Get(), eye_identity_depth_width * eye_identity_depth_width, 4U);
    write_stamps(d, block);
    const std::uint32_t constants[12]{e.depth_x, e.depth_y, e.render_width, e.render_height, eye_identity_depth_width,
        height, e.depth_inverted ? 1U : 0U, stamp(), index ? slot_depth_b : slot_depth_a, 0U, 0U, 0U};
    bind(list, d, pipe_depth, block, constants, 12U);
    list->Dispatch(eye_identity_depth_width / 8U, (height + 7U) / 8U, 1U);
    if (index == 0U) return;
    uav_barrier(list);
    const auto disparity = block_disparity;
    clear_block(d, disparity);
    write_uav_buffer(d, disparity, 0U, d.disparity.Get(), static_cast<UINT>(disparity_bytes / 4U), 4U);
    write_stamps(d, disparity);
    write_uav_buffer(d, disparity, 2U, d.depth[0].Get(), eye_identity_depth_width * eye_identity_depth_width, 4U);
    write_uav_buffer(d, disparity, 3U, d.depth[1].Get(), eye_identity_depth_width * eye_identity_depth_width, 4U);
    cycle.tiles = (eye_identity_depth_width / 16U) * (height / 8U);
    const std::uint32_t c[8]{eye_identity_depth_width, height, slot_depth_a, slot_depth_b,
        eye_identity_depth_width / 16U, height / 8U, 0U, 0U};
    bind(list, d, pipe_disparity, disparity, c, 8U);
    list->Dispatch(cycle.tiles, 1U, 1U);
    copy_out(list, d, d.disparity.Get(), region_disparity,
        (2ULL + UINT64{cycle.tiles} * eye_identity_disparity_stride) * 4U);
    add_job(list, d, region_disparity, now);
}

// Gradient thumbnail (thumbnail match) and low-resolution luminance (motion
// vector vote) of a view's final output.
void record_output(ID3D12GraphicsCommandList* list, Device12& d, const EyeIdentityGpuEvaluation12& e, unsigned index,
    std::uint64_t now, std::vector<unsigned>& spans) {
    const auto format = e.output ? color_srv_format(e.output->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
    const auto height = eye_identity_thumb_height(e.output_width, e.output_height, eye_identity_gradient_width);
    if (format == DXGI_FORMAT_UNKNOWN || !height ||
        !usable_texture(e.output, e.output_x, e.output_y, e.output_width, e.output_height)) return;
    const unsigned low_w = (std::max)(e.output_width / luma_scale, 1U), low_h = (std::max)(e.output_height / luma_scale, 1U);
    const bool luma = make_luma(d, index, low_w, low_h);
    transition(list, e.output, e.output_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    {
        SignalScope scope(list, d, signal_thumbnail, spans);
        const auto grad_block = index ? block_grad_b : block_grad_a;
        clear_block(d, grad_block);
        write_srv(d, grad_block, 0U, e.output, format);
        write_uav_buffer(d, grad_block, 0U, d.grad[index].Get(), eye_identity_gradient_width * eye_identity_gradient_width, 4U);
        write_stamps(d, grad_block);
        const std::uint32_t c[12]{e.output_x, e.output_y, e.output_width, e.output_height, eye_identity_gradient_width,
            height, 0U, stamp(), index ? slot_grad_b : slot_grad_a, 0U, 0U, 0U};
        bind(list, d, pipe_gradient, grad_block, c, 12U);
        list->Dispatch(eye_identity_gradient_width / 8U, (height + 7U) / 8U, 1U);
    }
    if (luma) {
        SignalScope scope(list, d, signal_motion, spans);
        const auto luma_block = index ? block_luma_b : block_luma_a;
        clear_block(d, luma_block);
        write_srv(d, luma_block, 0U, e.output, format);
        write_stamps(d, luma_block);
        write_uav_texture(d, luma_block, 2U, d.luma[index].Get());
        const std::uint32_t l[8]{e.output_x, e.output_y, e.output_width, e.output_height, low_w, low_h, stamp(),
            index ? slot_luma_b : slot_luma_a};
        const std::uint32_t l9[9]{l[0], l[1], l[2], l[3], l[4], l[5], l[6], l[7], luma_scale};
        bind(list, d, pipe_luma, luma_block, l9, 9U);
        list->Dispatch((low_w + 7U) / 8U, (low_h + 7U) / 8U, 1U);
        cycle.out_width[index] = e.output_width;
        cycle.out_height[index] = e.output_height;
    }
    transition(list, e.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, e.output_state);
    cycle.grad_height[index] = height;
    {
        SignalScope scope(list, d, signal_thumbnail, spans);
        copy_out(list, d, d.grad[index].Get(), index ? region_grad_b : region_grad_a, grad_bytes);
    }
    add_job(list, d, index ? region_grad_b : region_grad_a, now);
}

void record_motion(ID3D12GraphicsCommandList* list, Device12& d, const EyeIdentityGpuEvaluation12& e, unsigned index,
    std::uint64_t now, std::vector<unsigned>& spans) {
    const auto out_format = e.output ? color_srv_format(e.output->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
    const auto mv_format = e.motion ? motion_srv_format(e.motion->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
    if (out_format == DXGI_FORMAT_UNKNOWN || mv_format == DXGI_FORMAT_UNKNOWN ||
        e.output_width != cycle.out_width[index] || e.output_height != cycle.out_height[index] ||
        !usable_texture(e.output, e.output_x, e.output_y, e.output_width, e.output_height) ||
        !usable_texture(e.motion, e.mv_x, e.mv_y, e.mv_width, e.mv_height) ||
        !std::isfinite(e.mv_scale_x) || !std::isfinite(e.mv_scale_y)) return;
    SignalScope scope(list, d, signal_motion, spans);
    transition(list, e.output, e.output_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const auto block = index ? block_mv_b : block_mv_a;
    clear_block(d, block);
    write_srv(d, block, 0U, e.output, out_format);
    write_srv(d, block, 1U, e.motion, mv_format);
    write_uav_buffer(d, block, 0U, d.samples[index].Get(), eye_identity_vote_points, 16U);
    write_stamps(d, block);
    std::uint32_t c[12]{e.output_x, e.output_y, e.output_width, e.output_height, e.mv_x, e.mv_y, e.mv_width, e.mv_height,
        0U, 0U, stamp(), index ? slot_mv_b : slot_mv_a};
    std::memcpy(&c[8], &e.mv_scale_x, 4U);
    std::memcpy(&c[9], &e.mv_scale_y, 4U);
    bind(list, d, pipe_mv_sample, block, c, 12U);
    list->Dispatch(8U, 9U, 1U);
    transition(list, e.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, e.output_state);
    if (index == 0U || !d.luma[0] || !d.luma[1]) return;
    uav_barrier(list);
    const auto vote = block_vote;
    clear_block(d, vote);
    write_uav_buffer(d, vote, 0U, d.votes.Get(), eye_identity_vote_points + 4U, 4U);
    write_stamps(d, vote);
    write_uav_texture(d, vote, 2U, d.luma[0].Get());
    write_uav_texture(d, vote, 3U, d.luma[1].Get());
    write_uav_buffer(d, vote, 4U, d.samples[0].Get(), eye_identity_vote_points, 16U);
    write_uav_buffer(d, vote, 5U, d.samples[1].Get(), eye_identity_vote_points, 16U);
    const std::uint32_t v[9]{cycle.out_width[0], cycle.out_height[0], cycle.out_width[1], cycle.out_height[1],
        slot_luma_a, slot_luma_b, slot_mv_a, slot_mv_b, luma_scale};
    bind(list, d, pipe_mv_vote, vote, v, 9U);
    list->Dispatch(8U, 9U, 1U);
    copy_out(list, d, d.votes.Get(), region_votes, votes_bytes);
    add_job(list, d, region_votes, now);
}

// Thumbnail match sums on the GPU, recorded after the second eye image's
// gradient. All four gradient thumbnails must be ordered before it: the
// outputs' lists already submitted to this queue or completed.
bool outputs_ordered_before(ID3D12CommandQueue* queue) {
    for (const auto region : {region_grad_a, region_grad_b}) {
        if (cycle.done[region]) continue;
        bool ordered{};
        for (const auto& job : jobs)
            if (job.cycle == cycle.id && job.region == region && job.readback && job.queue.Get() == queue) ordered = true;
        if (!ordered) return false;
    }
    return true;
}
void record_ncc(ID3D12GraphicsCommandList* list, Device12& d, unsigned height, std::vector<unsigned>& spans) {
    SignalScope scope(list, d, signal_thumbnail, spans);
    uav_barrier(list);
    clear_block(d, block_ncc);
    write_uav_buffer(d, block_ncc, 0U, d.ncc.Get(), static_cast<UINT>(ncc_bytes / 4U), 4U);
    write_stamps(d, block_ncc);
    for (unsigned i = 0; i < 4U; ++i)
        write_uav_buffer(d, block_ncc, 2U + i, d.grad[i].Get(), eye_identity_gradient_width * eye_identity_gradient_width, 4U);
    const std::uint32_t c[8]{eye_identity_gradient_width, height, 0U, 0U, slot_grad_a, slot_grad_b, slot_sub_0, slot_sub_1};
    bind(list, d, pipe_ncc, block_ncc, c, 8U);
    list->Dispatch(ncc_pairs * ncc_offsets, 1U, 1U);
    copy_out(list, d, d.ncc.Get(), region_ncc, ncc_bytes);
}

bool stamps_match(std::uint32_t a, std::uint32_t b) {
    const auto expected = stamp();
    return a == expected && b == expected;
}
std::uint32_t float_bits(float value) {
    std::uint32_t bits{};
    std::memcpy(&bits, &value, 4U);
    return bits;
}

void finalize_body_locked();
void finalize_locked(bool timed_out = false) {
    if (cycle.finalized) return;
    const auto start = now_ns();
    finalize_body_locked();
    eye_identity_cost_add(cost.decode_calls, cost.decode_ns, cost.decode_max_ns, now_ns() - start);
    bool results{};
    for (const bool done : cycle.done) results |= done;
    if (results) cost.results.fetch_add(1U, std::memory_order_relaxed);
    if (timed_out) cost.timed_out.fetch_add(1U, std::memory_order_relaxed);
    if (cycle.spans && cycle.spans_read == cycle.spans) {
        eye_identity_cost_add(cost.gpu_samples, cost.gpu_ns, cost.gpu_max_ns, cycle.gpu_ns);
        cost.signal_cycles.fetch_add(1U, std::memory_order_relaxed);
        for (unsigned s = 0; s < signal_count; ++s) {
            cost.signal_gpu_ns[s].fetch_add(cycle.signal_gpu_ns[s], std::memory_order_relaxed);
            cost.signal_record_ns[s].fetch_add(cycle.signal_record_ns[s], std::memory_order_relaxed);
            auto seen = cost.signal_gpu_max_ns[s].load(std::memory_order_relaxed);
            while (cycle.signal_gpu_ns[s] > seen &&
                !cost.signal_gpu_max_ns[s].compare_exchange_weak(seen, cycle.signal_gpu_ns[s], std::memory_order_relaxed)) {}
        }
    }
}
void finalize_body_locked() {
    cycle.finalized = true;
    // GPU results say which view is left; compare them with the assignment
    // of now, which the vote may have changed since frame 1.
    bool calibrated_a{}, calibrated_b{};
    cycle.assigned_a = eye_identity_assigned_eye_for(cycle.view_a, &calibrated_a);
    cycle.assigned_b = cycle.view_b ? eye_identity_assigned_eye_for(cycle.view_b, &calibrated_b) : -1;
    const bool calibrated = calibrated_a && calibrated_b;
    bool decided{}, disagreed{};
    if (cycle.recorded[region_disparity]) {
        int left = -1;
        bool shared{};
        if (cycle.done[region_disparity] && cycle.disparity.size() >= 2U &&
            stamps_match(float_bits(cycle.disparity[0]), float_bits(cycle.disparity[1]))) {
            const auto disparity = eye_identity_aggregate_disparity(cycle.disparity.data() + 2, cycle.tiles);
            const auto decision = left_view_from_depth_disparity(disparity);
            left = decision.left;
            shared = decision.shared_camera;
            // A few samples of what the decision saw, for checking in games.
            static std::uint64_t logged{};
            if (++logged <= 5U || logged % 300U == 0U)
                trace_event("EYEID depth disparity cycle=%llu valid=%d near_shift=%.1f far_shift=%.1f near_margin=%.2f "
                    "tiles=%u left=%d shared=%d assigned_a=%d", static_cast<unsigned long long>(cycle.id),
                    disparity.valid ? 1 : 0, disparity.near_shift, disparity.far_shift, disparity.near_margin,
                    disparity.near_tiles, left, shared ? 1 : 0, cycle.assigned_a);
        }
        if (shared) eye_identity_note_shared_camera();
        else eye_identity_note_pair(EyeIdentitySignal::depth_disparity, left, cycle.assigned_a, cycle.assigned_b,
            calibrated);
    }
    if (cycle.recorded[region_grad_a] && cycle.recorded[region_grad_b]) {
        int left = -1;
        const bool complete = cycle.done[region_grad_a] && cycle.done[region_grad_b] && cycle.done[region_sub_0] &&
            cycle.done[region_sub_1];
        const auto h = cycle.grad_height[0];
        const auto& n = cycle.ncc;
        const bool gpu_sums = cycle.done[region_ncc] && n.size() == ncc_bytes / 4U &&
            stamps_match(float_bits(n[0]), float_bits(n[1])) && stamps_match(float_bits(n[1]), float_bits(n[2])) &&
            stamps_match(float_bits(n[2]), float_bits(n[3]));
        if (complete && h && cycle.grad_height[1] == h && cycle.grad_height[2] == h && cycle.grad_height[3] == h) {
            std::array<std::array<float, 2>, 2> scores{};
            for (unsigned out = 0; out < 2U; ++out)
                for (unsigned eye = 0; eye < 2U; ++eye) {
                    if (gpu_sums) {
                        // Best correlation over the 25 offsets the GPU summed.
                        float best = -1.F;
                        for (unsigned o = 0; o < ncc_offsets; ++o) {
                            const float* s = n.data() + 4U + ((out * 2U + eye) * ncc_offsets + o) * 6U;
                            best = (std::max)(best, eye_identity_ncc_from_sums(s[0], s[1], s[2], s[3], s[4], s[5]));
                        }
                        scores[out][eye] = best;
                    } else {
                        scores[out][eye] = eye_identity_thumbnail_ncc(cycle.grads[out].data(),
                            cycle.grads[2U + eye].data(), eye_identity_gradient_width, h);
                    }
                }
            (gpu_sums ? cost.compare_gpu : cost.compare_cpu).fetch_add(1U, std::memory_order_relaxed);
            const int eye_a = eye_from_thumbnail_scores(scores);
            left = eye_a < 0 ? -1 : eye_a;
        }
        disagreed |= eye_identity_note_pair(EyeIdentitySignal::thumbnail_match, left, cycle.assigned_a,
            cycle.assigned_b, calibrated);
        decided |= left >= 0;
    }
    if (cycle.recorded[region_votes]) {
        std::array<int, 2> votes{-1, -1};
        const auto& v = cycle.votes;
        if (cycle.done[region_votes] && v.size() == eye_identity_vote_points + 4U &&
            stamps_match(v[eye_identity_vote_points], v[eye_identity_vote_points + 1U]) &&
            stamps_match(v[eye_identity_vote_points + 2U], v[eye_identity_vote_points + 3U])) {
            const auto counts = eye_identity_sum_votes(v.data(), eye_identity_vote_points);
            for (unsigned i = 0; i < 2U; ++i) votes[i] = motion_vector_vote(counts.own[i], counts.other[i]);
        }
        // Own vectors explaining the output agree with this view's pairing;
        // the other view's vectors explaining it better disagree.
        const std::array<int, 2> assigned{cycle.assigned_a, cycle.assigned_b};
        const std::array<DlssViewId, 2> views{cycle.view_a, cycle.view_b};
        for (unsigned i = 0; i < 2U; ++i) {
            // Without an assignment a decided vote still counts as unassigned.
            const int eye = votes[i] < 0 ? -1 : assigned[i] < 0 ? 0 : votes[i] == 1 ? assigned[i] : assigned[i] ^ 1;
            eye_identity_note_verdict(EyeIdentitySignal::motion_vector_vote, views[i], cycle.id, eye, assigned[i],
                calibrated);
        }
    }
    // A burst ends on image match with no atlas disagreement since the last
    // cycle. Depth is left out: in some games it is too noisy to ever settle;
    // the motion vector vote holds for either eye assignment.
    static std::uint64_t previous_finish_ms{};
    const auto now = GetTickCount64();
    disagreed |= eye_identity_disagreed_since(EyeIdentitySignal::atlas_subrect, previous_finish_ms);
    previous_finish_ms = now;
    if (eye_identity_vote_inconsistent(now)) eye_identity_burst.inconsistent(now);
    else eye_identity_burst.cycle_finished(decided, disagreed, now);
}

void read_job_locked(Job& job) {
    if (job.cycle != cycle.id || cycle.finalized) return;
    UINT64 bytes{};
    switch (job.region) {
    case region_disparity: bytes = (2ULL + UINT64{cycle.tiles} * eye_identity_disparity_stride) * 4U; break;
    case region_votes: bytes = votes_bytes; break;
    case region_ncc: bytes = ncc_bytes; break;
    default: bytes = grad_bytes; break;
    }
    const D3D12_RANGE range{static_cast<SIZE_T>(region_offset[job.region]),
        static_cast<SIZE_T>(region_offset[job.region] + bytes)};
    void* mapped{};
    if (FAILED(job.device->readback->Map(0U, &range, &mapped)) || !mapped) return;
    const auto* source = static_cast<const std::byte*>(mapped) + region_offset[job.region];
    switch (job.region) {
    case region_disparity:
        cycle.disparity.resize(static_cast<std::size_t>(bytes / 4U));
        std::memcpy(cycle.disparity.data(), source, static_cast<std::size_t>(bytes));
        break;
    case region_votes:
        cycle.votes.resize(static_cast<std::size_t>(bytes / 4U));
        std::memcpy(cycle.votes.data(), source, static_cast<std::size_t>(bytes));
        break;
    case region_ncc:
        cycle.ncc.resize(static_cast<std::size_t>(bytes / 4U));
        std::memcpy(cycle.ncc.data(), source, static_cast<std::size_t>(bytes));
        break;
    default: {
        auto& g = cycle.grads[job.region - region_grad_a];
        g.resize(static_cast<std::size_t>(bytes / 4U));
        std::memcpy(g.data(), source, static_cast<std::size_t>(bytes));
        break;
    }
    }
    const D3D12_RANGE none{0U, 0U};
    job.device->readback->Unmap(0U, &none);
    cycle.done[job.region] = true;
}

void collect_locked(std::uint64_t now, bool present) {
    // A removed device never completes its fences; stop here for good.
    if (!jobs.empty() && jobs.front().device && device_lost(jobs.front().device->device.Get())) {
        jobs.clear();
        return;
    }
    for (auto it = jobs.begin(); it != jobs.end();) {
        auto& job = *it;
        // Some hosts report a submission before the real ExecuteCommandLists,
        // so the fence is signalled only at present.
        if (present && job.queue && !job.fence) {
            ComPtr<ID3D12Fence> fence;
            if (SUCCEEDED(job.device->device->CreateFence(0U, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
                SUCCEEDED(job.queue->Signal(fence.Get(), 1U))) {
                job.fence = fence;
                job.value = 1U;
            }
        }
        if (job.fence && job.fence->GetCompletedValue() >= job.value) {
            if (job.readback) read_job_locked(job);
            read_spans_locked(job);
            it = jobs.erase(it);
            continue;
        }
        // An abandoned recording never completes; its resources stay owned by
        // the device context, so dropping the record is safe.
        if (now - job.created_ms > 3000U) { it = jobs.erase(it); continue; }
        ++it;
    }
    if (!cycle.finalized) {
        bool pending{};
        for (const auto& job : jobs) pending |= job.cycle == cycle.id;
        // Done once nothing more can arrive: frame 2 and the submitted eyes
        // are wanted only for a short while after frame 1.
        if (!pending && (!schedule.waiting(now) || now - cycle.started_ms > 400U)) finalize_locked();
        else if (now - cycle.started_ms > 3000U) finalize_locked(pending);
    }
}
void evaluation_body(const EyeIdentityGpuEvaluation12& e) {
    if (!e.list || !e.view) return;
    // Compute passes and timestamps need a direct or compute list.
    const auto type = e.list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    ComPtr<ID3D12Device> device;
    if (FAILED(e.list->GetDevice(IID_PPV_ARGS(&device)))) return;
    std::lock_guard lock(mutex);
    const auto now = GetTickCount64();
    collect_locked(now, false);
    auto* d = device_for(device.Get());
    if (!d) return;
    const bool idle = cycle.finalized && jobs.empty();
    const auto step = schedule.on_evaluation(e.view, e.output_width, e.output_height, now, idle,
        eye_identity_burst.active(now), eye_identity_deciding());
    if (step == EyeIdentityGpuStep::none) return;
    if (step == EyeIdentityGpuStep::abandon) {
        // View A again without B: this cycle ends quietly, nothing recorded
        // for it is counted, and the next starts once A's work is done.
        if (!cycle.recorded[region_disparity] && !cycle.recorded[region_grad_b]) cycle.finalized = true;
        return;
    }
    if (device_lost(device.Get())) return;
    const auto record_start = now_ns();
    bool calibrated{};
    std::vector<unsigned> spans;
    switch (step) {
    case EyeIdentityGpuStep::first_a: {
        if (cycle.id == schedule.cycle()) { schedule.cancel(); return; }
        cycle = {};
        cycle.id = schedule.cycle();
        cycle.started_ms = now;
        cycle.device = d;
        cycle.finalized = false;
        cycle.view_a = e.view;
        cycle.assigned_a = eye_identity_assigned_eye_for(e.view, &calibrated);
        cycle.calibrated = calibrated;
        cost.cycles.fetch_add(1U, std::memory_order_relaxed);
        record_depth(e.list, *d, e, 0U, now, spans);
        record_output(e.list, *d, e, 0U, now, spans);
        break;
    }
    case EyeIdentityGpuStep::first_b:
        if (cycle.device != d || cycle.id != schedule.cycle()) { schedule.cancel(); return; }
        cycle.view_b = e.view;
        cycle.assigned_b = eye_identity_assigned_eye_for(e.view, &calibrated);
        cycle.calibrated = cycle.calibrated && calibrated;
        record_depth(e.list, *d, e, 1U, now, spans);
        record_output(e.list, *d, e, 1U, now, spans);
        break;
    case EyeIdentityGpuStep::second_a:
    case EyeIdentityGpuStep::second_b:
        if (cycle.device != d || cycle.id != schedule.cycle()) { schedule.cancel(); return; }
        record_motion(e.list, *d, e, step == EyeIdentityGpuStep::second_a ? 0U : 1U, now, spans);
        break;
    default: break;
    }
    track(e.list, *d, now);
    attach_spans(e.list, spans);
    eye_identity_cost_add(cost.record_calls, cost.record_ns, cost.record_max_ns, now_ns() - record_start);
}

void submission_body(ID3D12Resource* image, ID3D12CommandQueue* queue, D3D12_RESOURCE_STATES state,
    unsigned eye, unsigned slice, float u0, float v0, float u1, float v1) {
    if (!image || !queue || eye > 1U) return;
    // Our own list's Reset and ExecuteCommandLists are not game recordings.
    Calibration12InternalWork internal;
    std::lock_guard lock(mutex);
    const auto now = GetTickCount64();
    if (cycle.finalized || !cycle.device || !cycle.recorded[region_grad_a] || !cycle.recorded[region_grad_b]) return;
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    ComPtr<ID3D12Device> device;
    if (FAILED(image->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != cycle.device->device.Get()) return;
    if (device_lost(device.Get())) return;
    for (const float v : {u0, v0, u1, v1}) if (!std::isfinite(v) || v < 0.F || v > 1.F) return;
    if (u1 <= u0 || v1 <= v0 || !schedule.want_submission(eye, now)) return;
    const auto record_start = now_ns();
    auto& d = *cycle.device;
    const auto desc = image->GetDesc();
    const auto format = color_srv_format(desc.Format);
    if (format == DXGI_FORMAT_UNKNOWN || desc.Width > UINT32_MAX || slice >= desc.DepthOrArraySize) return;
    const auto width = static_cast<unsigned>(desc.Width);
    const unsigned x = static_cast<unsigned>(u0 * width), y = static_cast<unsigned>(v0 * desc.Height);
    const unsigned w = static_cast<unsigned>((u1 - u0) * width), h = static_cast<unsigned>((v1 - v0) * desc.Height);
    const auto height = eye_identity_thumb_height(w, h, eye_identity_gradient_width);
    if (!height || !usable_texture(image, x, y, w, h)) return;
    Capture* capture{};
    for (auto& c : d.captures) {
        if (!c.allocator) {
            if (FAILED(d.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c.allocator))) ||
                FAILED(d.device->CreateCommandList(0U, D3D12_COMMAND_LIST_TYPE_DIRECT, c.allocator.Get(), nullptr,
                    IID_PPV_ARGS(&c.list))) ||
                FAILED(d.device->CreateFence(0U, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)))) {
                c = {};
                return;
            }
            c.list->Close();
        }
        if (c.fence->GetCompletedValue() >= c.value) { capture = &c; break; }
    }
    if (!capture || FAILED(capture->allocator->Reset()) || FAILED(capture->list->Reset(capture->allocator.Get(), nullptr)))
        return;
    auto* list = capture->list.Get();
    const auto block = eye ? block_sub_1 : block_sub_0;
    const auto region = eye ? region_sub_1 : region_sub_0;
    std::vector<unsigned> spans;
    {
        SignalScope scope(list, d, signal_thumbnail, spans);
        transition(list, image, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        clear_block(d, block);
        write_srv(d, block, 0U, image, format, slice);
        write_uav_buffer(d, block, 0U, d.grad[2U + eye].Get(), eye_identity_gradient_width * eye_identity_gradient_width, 4U);
        write_stamps(d, block);
        const std::uint32_t c[12]{x, y, w, h, eye_identity_gradient_width, height, slice, stamp(),
            eye ? slot_sub_1 : slot_sub_0, 0U, 0U, 0U};
        bind(list, d, pipe_gradient, block, c, 12U);
        list->Dispatch(eye_identity_gradient_width / 8U, (height + 7U) / 8U, 1U);
        transition(list, image, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, state);
        copy_out(list, d, d.grad[2U + eye].Get(), region, grad_bytes);
    }
    // With the other eye's image already on this queue, the comparison runs
    // here on the GPU; otherwise the CPU compares the read-back thumbnails.
    const auto other = eye ? region_sub_0 : region_sub_1;
    bool other_ordered = cycle.done[other];
    for (const auto& job : jobs)
        if (job.cycle == cycle.id && job.region == other && job.queue.Get() == queue) other_ordered = true;
    const auto h0 = cycle.grad_height[0];
    const bool ncc = cycle.recorded[other] && other_ordered && outputs_ordered_before(queue) && h0 == height &&
        cycle.grad_height[1] == h0 && cycle.grad_height[2U + (eye ^ 1U)] == h0;
    if (ncc) record_ncc(list, d, height, spans);
    if (FAILED(list->Close())) return;
    ID3D12CommandList* lists[]{list};
    queue->ExecuteCommandLists(1U, lists);
    if (FAILED(queue->Signal(capture->fence.Get(), ++capture->value))) return;
    Job job{};
    job.queue = queue;
    job.fence = capture->fence;
    job.value = capture->value;
    job.device = &d;
    job.region = region;
    job.cycle = cycle.id;
    job.created_ms = job.submitted_ms = now;
    for (const auto span : spans) if (span != UINT32_MAX) job.spans.push_back(span);
    if (ncc) {
        Job sums = job;
        sums.region = region_ncc;
        sums.spans.clear();
        jobs.push_back(std::move(sums));
        cycle.recorded[region_ncc] = true;
    }
    jobs.push_back(std::move(job));
    cycle.recorded[region] = true;
    cycle.grad_height[2U + eye] = height;
    eye_identity_cost_add(cost.record_calls, cost.record_ns, cost.record_max_ns, now_ns() - record_start);
}

void submitted_body(ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    if (!queue || !list) return;
    std::lock_guard lock(mutex);
    if (jobs.empty()) return;
    const auto token = list_token(list, false);
    const auto now = GetTickCount64();
    for (auto& job : jobs) {
        if (job.queue || !job.list) continue;
        if (job.list.Get() != list && (!token || job.token != token)) continue;
        job.queue = queue;
        job.submitted_ms = now;
        job.list.Reset();
    }
}

void list_reset_body(ID3D12GraphicsCommandList* list) {
    if (!list) return;
    std::lock_guard lock(mutex);
    if (jobs.empty()) return;
    const auto token = list_token(list, false);
    std::erase_if(jobs, [&](const Job& job) {
        return !job.queue && job.list && (job.list.Get() == list || (token && job.token == token));
    });
}

void collect_body() {
    std::lock_guard lock(mutex);
    if (jobs.empty() && cycle.finalized) return;
    collect_locked(GetTickCount64(), true);
}
} // namespace

void eye_identity_gpu12_evaluation(const EyeIdentityGpuEvaluation12& e) noexcept {
    Entry entry;
    if (!entry.ok) return;
    try { evaluation_body(e); } catch (...) { disable("exception"); }
}
void eye_identity_gpu12_submission(ID3D12Resource* image, ID3D12CommandQueue* queue, D3D12_RESOURCE_STATES state,
    unsigned eye, unsigned slice, float u0, float v0, float u1, float v1) noexcept {
    Entry entry;
    if (!entry.ok) return;
    try { submission_body(image, queue, state, eye, slice, u0, v0, u1, v1); } catch (...) { disable("exception"); }
}
void eye_identity_gpu12_submitted(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept {
    Entry entry;
    if (!entry.ok) return;
    try { submitted_body(queue, list); } catch (...) { disable("exception"); }
}
void eye_identity_gpu12_list_reset(ID3D12GraphicsCommandList* list) noexcept {
    Entry entry;
    if (!entry.ok) return;
    try { list_reset_body(list); } catch (...) { disable("exception"); }
}
void eye_identity_gpu12_collect() noexcept {
    Entry entry;
    if (!entry.ok) return;
    try { collect_body(); } catch (...) { disable("exception"); }
}
bool eye_identity_gpu12_disabled() noexcept { return disabled.load(std::memory_order_relaxed); }
bool eye_identity_gpu12_prepare_for_tests(ID3D12Device* device) noexcept {
    try {
        std::lock_guard lock(mutex);
        return device && device_for(device) != nullptr;
    } catch (...) { return false; }
}
void eye_identity_gpu12_reset_for_tests() noexcept { disabled.store(false, std::memory_order_relaxed); }
} // namespace cheeky::foveated_dlss

// Optional export for the OpenXR layer: a D3D12 eye image about to be released.
extern "C" __declspec(dllexport) void __cdecl CheekyEyeIdentity_SubmitImage12V1(void* image, void* queue,
    std::uint32_t state, std::uint32_t eye, std::uint32_t slice, float u0, float v0, float u1, float v1) noexcept {
    if (!cheeky::foveated_dlss::eye_identity_gpu_enabled()) return;
    cheeky::foveated_dlss::eye_identity_gpu12_submission(static_cast<ID3D12Resource*>(image),
        static_cast<ID3D12CommandQueue*>(queue), static_cast<D3D12_RESOURCE_STATES>(state), eye, slice, u0, v0, u1, v1);
}
