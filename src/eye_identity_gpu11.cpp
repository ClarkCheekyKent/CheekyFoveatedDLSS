#include "eye_identity_gpu.hpp"

#include "d3d_shaders.hpp"
#include "eye_identity_ledger.hpp"
#include "gaze_foveation.hpp"
#include "runtime.hpp"

#include <Windows.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace cheeky::foveated_dlss {
using Microsoft::WRL::ComPtr;
namespace {
// D3D11 depth disparity: the two depth thumbnails and the tile search run on
// the evaluating immediate context; the result is copied to a staging buffer
// that later evaluations map with DO_NOT_WAIT.
constexpr unsigned slot_a = 0U, slot_b = 1U;
constexpr unsigned max_tiles = (eye_identity_depth_width / 16U) * (eye_identity_depth_width / 8U);
constexpr UINT depth_elements = eye_identity_depth_width * eye_identity_depth_width;
constexpr UINT result_elements = 2U + max_tiles * eye_identity_disparity_stride;

struct Device11 {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11ComputeShader> depth, disparity;
    std::array<ComPtr<ID3D11Buffer>, 2> thumbs;
    std::array<ComPtr<ID3D11UnorderedAccessView>, 2> thumb_uavs;
    ComPtr<ID3D11Buffer> result, stamps, staging, constants;
    ComPtr<ID3D11UnorderedAccessView> result_uav, stamps_uav;
    bool ok{};
};

struct Cycle11 {
    std::uint64_t id{}, started_ms{};
    Device11* device{};
    ID3D11DeviceContext* context{};
    DlssViewId view_a{};
    int assigned_a{-1}, assigned_b{-1};
    bool calibrated{}, active{}, pending{};
    unsigned height{}, tiles{};
};

std::mutex mutex11;
std::vector<std::unique_ptr<Device11>> devices11;
EyeIdentityGpuSchedule schedule11;
Cycle11 cycle11;

bool make_structured(ID3D11Device* device, UINT elements, ComPtr<ID3D11Buffer>& buffer,
    ComPtr<ID3D11UnorderedAccessView>& uav) noexcept {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = elements * 4U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    desc.StructureByteStride = 4U;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = elements;
    return SUCCEEDED(device->CreateUnorderedAccessView(buffer.Get(), &ud, &uav));
}

Device11* device11_for(ID3D11Device* device) noexcept {
    for (auto& d : devices11) if (d->device.Get() == device) return d->ok ? d.get() : nullptr;
    if (devices11.size() >= 4U) return nullptr;
    auto created = std::make_unique<Device11>();
    auto& d = *created;
    d.device = device;
    devices11.push_back(std::move(created));
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return nullptr;
    if (FAILED(device->CreateComputeShader(d3d_shaders::eyeid_depth.data, d3d_shaders::eyeid_depth.size, nullptr, &d.depth)) ||
        FAILED(device->CreateComputeShader(d3d_shaders::eyeid_disparity.data, d3d_shaders::eyeid_disparity.size, nullptr,
            &d.disparity)))
        return nullptr;
    if (!make_structured(device, depth_elements, d.thumbs[0], d.thumb_uavs[0]) ||
        !make_structured(device, depth_elements, d.thumbs[1], d.thumb_uavs[1]) ||
        !make_structured(device, result_elements, d.result, d.result_uav) ||
        !make_structured(device, 16U, d.stamps, d.stamps_uav))
        return nullptr;
    D3D11_BUFFER_DESC staging{};
    staging.ByteWidth = result_elements * 4U;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_BUFFER_DESC constants{};
    constants.ByteWidth = 64U;
    constants.Usage = D3D11_USAGE_DEFAULT;
    constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateBuffer(&staging, nullptr, &d.staging)) ||
        FAILED(device->CreateBuffer(&constants, nullptr, &d.constants)))
        return nullptr;
    d.ok = true;
    trace_event("EYEID GPU D3D11 ready device=%p", device);
    return &d;
}

DXGI_FORMAT depth_format11(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// Saves and restores the compute bindings the passes touch.
class ComputeBindings {
public:
    explicit ComputeBindings(ID3D11DeviceContext* context) noexcept : context_(context) {
        count_ = static_cast<UINT>(classes_.size());
        context_->CSGetShader(&shader_, classes_.data(), &count_);
        context_->CSGetShaderResources(0U, 2U, srvs_);
        context_->CSGetUnorderedAccessViews(0U, 6U, uavs_);
        context_->CSGetConstantBuffers(0U, 1U, &constants_);
    }
    ~ComputeBindings() {
        ID3D11UnorderedAccessView* none[6]{};
        context_->CSSetUnorderedAccessViews(0U, 6U, none, nullptr);
        context_->CSSetShaderResources(0U, 2U, srvs_);
        // Initial counts of -1 keep any append/consume counters unchanged.
        const UINT keep[6]{~0U, ~0U, ~0U, ~0U, ~0U, ~0U};
        context_->CSSetUnorderedAccessViews(0U, 6U, uavs_, keep);
        context_->CSSetConstantBuffers(0U, 1U, &constants_);
        context_->CSSetShader(shader_, classes_.data(), count_);
        if (shader_) shader_->Release();
        for (UINT i = 0; i < count_; ++i) if (classes_[i]) classes_[i]->Release();
        for (auto* v : srvs_) if (v) v->Release();
        for (auto* v : uavs_) if (v) v->Release();
        if (constants_) constants_->Release();
    }
    ComputeBindings(const ComputeBindings&) = delete;
    ComputeBindings& operator=(const ComputeBindings&) = delete;

private:
    ID3D11DeviceContext* context_{};
    ID3D11ComputeShader* shader_{};
    std::array<ID3D11ClassInstance*, 256> classes_{};
    UINT count_{};
    ID3D11ShaderResourceView* srvs_[2]{};
    ID3D11UnorderedAccessView* uavs_[6]{};
    ID3D11Buffer* constants_{};
};

bool record_depth11(ID3D11DeviceContext* context, Device11& d, ID3D11Resource* depth, std::uint32_t x,
    std::uint32_t y, std::uint32_t width, std::uint32_t height, bool inverted, unsigned index) noexcept {
    ComPtr<ID3D11Texture2D> texture;
    if (!depth || FAILED(depth->QueryInterface(IID_PPV_ARGS(&texture)))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const auto format = depth_format11(desc.Format);
    const auto thumb_height = eye_identity_thumb_height(width, height, eye_identity_depth_width, 8U);
    if (format == DXGI_FORMAT_UNKNOWN || !thumb_height || desc.SampleDesc.Count != 1U ||
        !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) || x > desc.Width || width > desc.Width - x ||
        y > desc.Height || height > desc.Height - y) return false;
    if (index == 1U && thumb_height != cycle11.height) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MipLevels = 1U;
    sd.Texture2DArray.ArraySize = 1U;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(d.device->CreateShaderResourceView(texture.Get(), &sd, &srv))) return false;
    const auto stamp = static_cast<std::uint32_t>(cycle11.id);
    const ComputeBindings saved{context};
    ID3D11UnorderedAccessView* none[6]{};
    context->CSSetUnorderedAccessViews(0U, 6U, none, nullptr);
    std::uint32_t c[16]{x, y, width, height, eye_identity_depth_width, thumb_height, inverted ? 1U : 0U, stamp,
        index ? slot_b : slot_a};
    context->UpdateSubresource(d.constants.Get(), 0U, nullptr, c, 0U, 0U);
    context->CSSetShader(d.depth.Get(), nullptr, 0U);
    ID3D11ShaderResourceView* srvs[2]{srv.Get(), nullptr};
    context->CSSetShaderResources(0U, 2U, srvs);
    ID3D11UnorderedAccessView* uavs[2]{d.thumb_uavs[index].Get(), d.stamps_uav.Get()};
    context->CSSetUnorderedAccessViews(0U, 2U, uavs, nullptr);
    context->CSSetConstantBuffers(0U, 1U, d.constants.GetAddressOf());
    context->Dispatch(eye_identity_depth_width / 8U, (thumb_height + 7U) / 8U, 1U);
    if (index == 0U) {
        cycle11.height = thumb_height;
        return true;
    }
    ID3D11ShaderResourceView* no_srvs[2]{};
    context->CSSetShaderResources(0U, 2U, no_srvs);
    const std::uint32_t tiles_x = eye_identity_depth_width / 16U, tiles_y = thumb_height / 8U;
    std::uint32_t dc[16]{eye_identity_depth_width, thumb_height, slot_a, slot_b, tiles_x, tiles_y};
    context->UpdateSubresource(d.constants.Get(), 0U, nullptr, dc, 0U, 0U);
    context->CSSetShader(d.disparity.Get(), nullptr, 0U);
    ID3D11UnorderedAccessView* duavs[4]{d.result_uav.Get(), d.stamps_uav.Get(), d.thumb_uavs[0].Get(),
        d.thumb_uavs[1].Get()};
    context->CSSetUnorderedAccessViews(0U, 4U, duavs, nullptr);
    context->Dispatch(tiles_x * tiles_y, 1U, 1U);
    context->CSSetUnorderedAccessViews(0U, 6U, none, nullptr);
    context->CopyResource(d.staging.Get(), d.result.Get());
    cycle11.tiles = tiles_x * tiles_y;
    return true;
}

void finish11(int left, bool shared) noexcept {
    cycle11.active = cycle11.pending = false;
    if (shared) eye_identity_note_shared_camera();
    else eye_identity_note_pair(EyeIdentitySignal::depth_disparity, left, cycle11.assigned_a, cycle11.assigned_b,
        cycle11.calibrated);
}

// Reads a finished result without waiting; abstains on failure or timeout.
void poll11(ID3D11DeviceContext* context, std::uint64_t now) noexcept {
    if (!cycle11.pending || context != cycle11.context) {
        if (cycle11.pending && now - cycle11.started_ms > 3000U) finish11(-1, false);
        return;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const auto hr = context->Map(cycle11.device->staging.Get(), 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        if (now - cycle11.started_ms > 3000U) finish11(-1, false);
        return;
    }
    if (FAILED(hr) || !mapped.pData) { finish11(-1, false); return; }
    std::vector<float> values(2U + static_cast<std::size_t>(cycle11.tiles) * eye_identity_disparity_stride);
    std::memcpy(values.data(), mapped.pData, values.size() * sizeof(float));
    context->Unmap(cycle11.device->staging.Get(), 0U);
    std::uint32_t a{}, b{};
    std::memcpy(&a, &values[0], 4U);
    std::memcpy(&b, &values[1], 4U);
    const auto expected = static_cast<std::uint32_t>(cycle11.id);
    if (a != expected || b != expected) { finish11(-1, false); return; }
    const auto decision = left_view_from_depth_disparity(
        eye_identity_aggregate_disparity(values.data() + 2, cycle11.tiles));
    finish11(decision.left, decision.shared_camera);
}
} // namespace

void eye_identity_gpu11_evaluation(ID3D11DeviceContext* context, DlssViewId view, ID3D11Resource* depth,
    std::uint32_t depth_x, std::uint32_t depth_y, std::uint32_t width, std::uint32_t height, bool inverted) noexcept {
    // Map needs the immediate context; deferred contexts are skipped.
    if (!context || !view || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return;
    std::lock_guard lock(mutex11);
    const auto now = GetTickCount64();
    poll11(context, now);
    // A cycle that never reached view B ends quietly.
    if (cycle11.active && !cycle11.pending && now - cycle11.started_ms > 1000U) cycle11.active = false;
    const auto step = schedule11.on_evaluation(view, width, height, now, !cycle11.active);
    if (step != EyeIdentityGpuStep::first_a && step != EyeIdentityGpuStep::first_b) return;
    auto* d = device11_for(device.Get());
    if (!d) { schedule11.cancel(); return; }
    bool calibrated{};
    if (step == EyeIdentityGpuStep::first_a) {
        if (cycle11.active && cycle11.id == schedule11.cycle()) {
            cycle11.active = false;
            schedule11.cancel();
            return;
        }
        cycle11 = {};
        cycle11.id = schedule11.cycle();
        cycle11.started_ms = now;
        cycle11.device = d;
        cycle11.context = context;
        cycle11.view_a = view;
        cycle11.assigned_a = eye_identity_assigned_eye_for(view, &calibrated);
        cycle11.calibrated = calibrated;
        cycle11.active = record_depth11(context, *d, depth, depth_x, depth_y, width, height, inverted, 0U);
        if (!cycle11.active) schedule11.cancel();
        return;
    }
    if (!cycle11.active || cycle11.pending || cycle11.device != d || cycle11.context != context ||
        cycle11.id != schedule11.cycle()) {
        schedule11.cancel();
        return;
    }
    cycle11.assigned_b = eye_identity_assigned_eye_for(view, &calibrated);
    cycle11.calibrated = cycle11.calibrated && calibrated;
    if (record_depth11(context, *d, depth, depth_x, depth_y, width, height, inverted, 1U)) cycle11.pending = true;
    else finish11(-1, false);
}
} // namespace cheeky::foveated_dlss
