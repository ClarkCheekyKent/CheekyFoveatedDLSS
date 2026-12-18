#include "backend.hpp"
#include "rr_contract.hpp"
#include "d3d12_output_contract.hpp"
#include "d3d_shaders.hpp"
#include "composite_constants.hpp"
#include "debug_exposure.hpp"
#include "diagnostics.hpp"
#include "peripheral_dlaa.hpp"
#include "gaze_foveation.hpp"
#include "eye_identity_ngx.hpp"
#include "fg_sr_region.hpp"
#include "crop_motion.hpp"
#include "motion_region.hpp"
#include "runtime.hpp"
#include "dlss_nr_lifetime.hpp"
#include "eye_calibration_d3d12.hpp"

#include <d3dcompiler.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <wrl/client.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace cheeky::foveated_dlss {
namespace {

struct CanonicalFeatureKey {
    std::uint32_t feature{};
    std::uint32_t input_width{};
    std::uint32_t input_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t perf_quality{};
    std::uint32_t create_flags{};
    std::array<std::uint32_t, 6U> presets{};
    std::array<std::uint32_t, 3U> rr_modes{};
    bool fix_motion_blur{};
};

struct CanonicalViewState {
    DlssViewId view_id{};
    CanonicalFeatureKey key{};
    NgxHandle* private_handle{};
    D3D12ReleaseFeatureFn release_feature{};
    CropGeometry last_crop{};
    std::uint64_t evaluations{}, resets{}, motion_corrections{};
    bool has_key{};
    bool has_crop{};
};

std::mutex canonical_views_mutex;
std::deque<CanonicalViewState> canonical_views;
std::atomic<std::uint64_t> direct_preparation_sequence{};
std::atomic<std::uint64_t> canonical_rejection_sequence{};
std::atomic<std::uint64_t> canonical_failure_sequence{};

enum class D3D12PrepareProbe : std::size_t {
    disabled,
    invalid_arguments,
    missing_resources,
    invalid_dimensions,
    coordinated_crop,
    get_device,
    resource_arguments,
    output_contract,
    resource_allocation,
    private_output,
    descriptor_heap,
    serialize_root_signature,
    create_root_signature,
    create_pipeline,
    resources_unavailable,
    evaluation_allocation,
    count,
};

std::array<
    std::atomic<std::uint32_t>,
    static_cast<std::size_t>(D3D12PrepareProbe::count)
> d3d12_prepare_probe_counts{};

[[nodiscard]] bool should_trace_prepare_rejection(
    const D3D12PrepareProbe probe
) noexcept {
    const auto index = static_cast<std::size_t>(probe);
    return d3d12_prepare_probe_counts[index].fetch_add(
        1U, std::memory_order_relaxed
    ) < 2U;
}


[[nodiscard]] bool same_key(
    const CanonicalFeatureKey& left,
    const CanonicalFeatureKey& right
) noexcept {
    return left.feature == right.feature &&
        left.input_width == right.input_width &&
        left.input_height == right.input_height &&
        left.output_width == right.output_width &&
        left.output_height == right.output_height &&
        left.perf_quality == right.perf_quality &&
        left.create_flags == right.create_flags &&
        left.presets == right.presets && left.rr_modes == right.rr_modes &&
        left.fix_motion_blur == right.fix_motion_blur;
}

[[nodiscard]] CanonicalViewState* find_view(const DlssViewId view_id) noexcept {
    for (auto& view : canonical_views) {
        if (view.view_id == view_id) return &view;
    }
    return nullptr;
}

[[nodiscard]] CanonicalFeatureKey make_key(
    const DlssFrameContract& contract,
    const CropGeometry& crop,
    const NgxParameters* const parameters
) noexcept {
    CanonicalFeatureKey key{};
    key.feature = contract.feature_id;
    key.input_width = crop.input_width;
    key.input_height = crop.input_height;
    key.output_width = crop.output_width;
    key.output_height = crop.output_height;
    key.perf_quality = contract.perf_quality;
    key.create_flags = contract.create_flags;
    constexpr std::array<const char*, 6U> names{
        "DLSS.Hint.Render.Preset.DLAA",
        "DLSS.Hint.Render.Preset.Quality",
        "DLSS.Hint.Render.Preset.Balanced",
        "DLSS.Hint.Render.Preset.Performance",
        "DLSS.Hint.Render.Preset.UltraPerformance",
        "DLSS.Hint.Render.Preset.UltraQuality",
    };
    for (std::size_t index{}; index < names.size(); ++index) {
        key.presets[index] = get_ngx_integer_bits(parameters, contract.feature_id == 13U ? rr_presets[index] : names[index]);
    }
    if (contract.feature_id == 13U) key.rr_modes = {
        get_ngx_integer_bits(parameters,"DLSS.Denoise.Mode"),
        get_ngx_integer_bits(parameters,"DLSS.Roughness.Mode"),
        get_ngx_integer_bits(parameters,"DLSS.Use.HW.Depth")};
    return key;
}

struct CanonicalParameterState {
    ID3D12Resource* color{};
    ID3D12Resource* depth{};
    ID3D12Resource* motion_vectors{};
    ID3D12Resource* exposure{};
    ID3D12Resource* output{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t out_width{};
    std::uint32_t out_height{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t color_x{};
    std::uint32_t color_y{};
    std::uint32_t depth_x{};
    std::uint32_t depth_y{};
    std::uint32_t mv_x{};
    std::uint32_t mv_y{};
    std::uint32_t output_x{};
    std::uint32_t output_y{};
    int output_subrects{};
    int reset{};
};

[[nodiscard]] ID3D12Resource* read_d3d12_resource(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    ID3D12Resource* value{};
    return parameters != nullptr && ngx_succeeded(parameters->Get(name, &value))
        ? value
        : nullptr;
}

[[nodiscard]] int read_int(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    int value{};
    return parameters != nullptr && ngx_succeeded(parameters->Get(name, &value))
        ? value
        : 0;
}

[[nodiscard]] CanonicalParameterState capture_parameters(
    const NgxParameters* const parameters
) noexcept {
    return {
        read_d3d12_resource(parameters, "Color"),
        read_d3d12_resource(parameters, "Depth"),
        read_d3d12_resource(parameters, "MotionVectors"),
        read_d3d12_resource(parameters, "ExposureTexture"),
        read_d3d12_resource(parameters, "Output"),
        get_ui(parameters, "Width"), get_ui(parameters, "Height"),
        get_ui(parameters, "OutWidth"), get_ui(parameters, "OutHeight"),
        get_ui(parameters, "DLSS.Render.Subrect.Dimensions.Width"),
        get_ui(parameters, "DLSS.Render.Subrect.Dimensions.Height"),
        get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.Color.Subrect.Base.Y"),
        get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y"),
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y"),
        get_ui(parameters, "DLSS.Output.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Output.Subrect.Base.Y"),
        read_int(parameters, "DLSS.Enable.Output.Subrects"),
        read_int(parameters, "Reset"),
    };
}

void restore_parameters(
    NgxParameters* const parameters,
    const CanonicalParameterState& state
) noexcept {
    parameters->Set("Color", state.color);
    parameters->Set("Depth", state.depth);
    parameters->Set("MotionVectors", state.motion_vectors);
    parameters->Set("ExposureTexture", state.exposure);
    parameters->Set("Output", state.output);
    parameters->Set("Width", state.width);
    parameters->Set("Height", state.height);
    parameters->Set("OutWidth", state.out_width);
    parameters->Set("OutHeight", state.out_height);
    parameters->Set("DLSS.Render.Subrect.Dimensions.Width", state.render_width);
    parameters->Set("DLSS.Render.Subrect.Dimensions.Height", state.render_height);
    parameters->Set("DLSS.Input.Color.Subrect.Base.X", state.color_x);
    parameters->Set("DLSS.Input.Color.Subrect.Base.Y", state.color_y);
    parameters->Set("DLSS.Input.Depth.Subrect.Base.X", state.depth_x);
    parameters->Set("DLSS.Input.Depth.Subrect.Base.Y", state.depth_y);
    parameters->Set("DLSS.Input.MV.Subrect.Base.X", state.mv_x);
    parameters->Set("DLSS.Input.MV.Subrect.Base.Y", state.mv_y);
    parameters->Set("DLSS.Output.Subrect.Base.X", state.output_x);
    parameters->Set("DLSS.Output.Subrect.Base.Y", state.output_y);
    parameters->Set("DLSS.Enable.Output.Subrects", state.output_subrects);
    parameters->Set("Reset", state.reset);
}

constexpr std::uint32_t descriptors_per_set = 4U;
constexpr std::uint32_t descriptor_set_count = 256U;

struct D3D12Resources {
    ID3D12Device* device{};
    ID3D12Resource* dlss_output{};
    ID3D12DescriptorHeap* descriptors{};
    ID3D12RootSignature* root_signature{};
    ID3D12PipelineState* composite_pipeline{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    DXGI_FORMAT output_format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t descriptor_size{};
    // Slots are immutable for the lifetime of their recording, including
    // unsubmitted lists and replays. Scratch output is shared only within one
    // recording, where successive evaluations execute in command order.
    NrLifetime lifetime;
    std::uint32_t next_descriptor_set{};
    std::uint32_t active_evaluations{};
    bool retired{};
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, descriptor_set_count> colors, outputs, exposures;
    std::uint64_t last_used{};
    D3D12Resources* next{};
};



// Protected by calibration12_execution_mutex(), also used by queue/reset hooks.
D3D12Resources* resource_list{};
std::uint64_t resource_use_sequence{};
constexpr std::size_t resource_cache_capacity = 8U;



void release_resources(D3D12Resources* const resources) noexcept {
    if (resources == nullptr) {
        return;
    }
    if (resources->composite_pipeline != nullptr) {
        resources->composite_pipeline->Release();
    }
    if (resources->root_signature != nullptr) {
        resources->root_signature->Release();
    }
    if (resources->descriptors != nullptr) {
        resources->descriptors->Release();
    }
    if (resources->dlss_output != nullptr) {
        resources->dlss_output->Release();
    }
    if (resources->device != nullptr) {
        resources->device->Release();
    }
    delete resources;
}

[[nodiscard]] D3D12Resources* create_resources(
    ID3D12Device* const device,
    ID3D12Resource* const game_output,
    const std::uint32_t output_width,
    const std::uint32_t output_height
) noexcept {
    if (device == nullptr || game_output == nullptr || output_width == 0U ||
        output_height == 0U) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::resource_arguments)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=resource_arguments "
                "device=%p output=%p requested=%ux%u",
                device, game_output, output_width, output_height
            );
        }
        return nullptr;
    }

    const auto output_description = game_output->GetDesc();
    const auto output_plan = plan_d3d12_output(
        output_description, output_width, output_height
    );
    if (!output_plan.compatible) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::output_contract)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=output_contract output=%p "
                "requested=%ux%u resource=%llux%u dimension=%u mips=%u "
                "array=%u samples=%u format=%u flags=0x%08X uav=%s",
                game_output,
                output_width,
                output_height,
                static_cast<unsigned long long>(output_description.Width),
                output_description.Height,
                static_cast<unsigned>(output_description.Dimension),
                output_description.MipLevels,
                output_description.DepthOrArraySize,
                output_description.SampleDesc.Count,
                static_cast<unsigned>(output_description.Format),
                static_cast<unsigned>(output_description.Flags),
                (output_description.Flags &
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0U
                    ? "yes" : "no"
            );
        }
        return nullptr;
    }

    auto* const resources = new (std::nothrow) D3D12Resources{};
    if (resources == nullptr) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::resource_allocation)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=resource_allocation "
                "requested=%ux%u format=%u",
                output_width,
                output_height,
                static_cast<unsigned>(output_description.Format)
            );
        }
        return nullptr;
    }
    resources->device = device;
    resources->device->AddRef();
    resources->output_width = output_width;
    resources->output_height = output_height;
    resources->output_format = output_description.Format;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1U;
    heap.VisibleNodeMask = 1U;
    auto private_description = output_plan.private_description;
    private_description.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &private_description,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&resources->dlss_output)
    );
    if (FAILED(result)) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::private_output)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=private_output "
                "hr=0x%08X requested=%ux%u format=%u flags=0x%08X",
                static_cast<unsigned>(result),
                output_width,
                output_height,
                static_cast<unsigned>(private_description.Format),
                static_cast<unsigned>(private_description.Flags)
            );
        }
        release_resources(resources);
        return nullptr;
    }
    resources->dlss_output->SetName(L"Cheeky Foveated DLSS-SR output");
    if (output_description.DepthOrArraySize > 1U) {
        trace_event(
            "D3D12 SR array output accepted slices=%u mips=%u compositeSlice=0 "
            "private=%ux%u privateSlices=1 privateMips=1",
            output_description.DepthOrArraySize, output_description.MipLevels,
            output_width, output_height
        );
    }

    D3D12_DESCRIPTOR_HEAP_DESC descriptor_description{};
    descriptor_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptor_description.NumDescriptors =
        descriptors_per_set * descriptor_set_count;
    descriptor_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    result = device->CreateDescriptorHeap(
        &descriptor_description,
        IID_PPV_ARGS(&resources->descriptors)
    );
    if (FAILED(result)) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::descriptor_heap)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=descriptor_heap "
                "hr=0x%08X descriptors=%u",
                static_cast<unsigned>(result),
                descriptor_description.NumDescriptors
            );
        }
        release_resources(resources);
        return nullptr;
    }
    resources->descriptor_size = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
    );

    D3D12_DESCRIPTOR_RANGE ranges[3]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2U;
    ranges[0].BaseShaderRegister = 0U;
    ranges[0].OffsetInDescriptorsFromTableStart = 0U;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1U;
    ranges[1].BaseShaderRegister = 0U;
    ranges[1].OffsetInDescriptorsFromTableStart = 0U;
    ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1U, 2U, 0U, 3U};

    D3D12_ROOT_PARAMETER root_parameters[3]{};
    root_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    const D3D12_DESCRIPTOR_RANGE srv_ranges[]{ranges[0], ranges[2]};
    root_parameters[0].DescriptorTable.NumDescriptorRanges = 2U;
    root_parameters[0].DescriptorTable.pDescriptorRanges = srv_ranges;
    root_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_parameters[1].DescriptorTable.NumDescriptorRanges = 1U;
    root_parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    root_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_parameters[2].Constants.ShaderRegister = 0U;
    root_parameters[2].Constants.Num32BitValues = 48U;

    D3D12_ROOT_SIGNATURE_DESC root_description{};
    root_description.NumParameters = 3U;
    root_description.pParameters = root_parameters;

    ID3DBlob* serialized_signature{};
    ID3DBlob* signature_errors{};
    result = D3D12SerializeRootSignature(
        &root_description,
        D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized_signature,
        &signature_errors
    );
    if (signature_errors != nullptr) {
        signature_errors->Release();
    }
    if (FAILED(result) || serialized_signature == nullptr) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::serialize_root_signature)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=serialize_root_signature "
                "hr=0x%08X blob=%p",
                static_cast<unsigned>(result), serialized_signature
            );
        }
        if (serialized_signature != nullptr) {
            serialized_signature->Release();
        }
        release_resources(resources);
        return nullptr;
    }
    result = device->CreateRootSignature(
        0U,
        serialized_signature->GetBufferPointer(),
        serialized_signature->GetBufferSize(),
        IID_PPV_ARGS(&resources->root_signature)
    );
    serialized_signature->Release();
    if (FAILED(result)) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::create_root_signature)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=create_root_signature "
                "hr=0x%08X",
                static_cast<unsigned>(result)
            );
        }
        release_resources(resources);
        return nullptr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_description{};
    pipeline_description.pRootSignature = resources->root_signature;
    pipeline_description.CS.pShaderBytecode = d3d_shaders::composite12.data;
    pipeline_description.CS.BytecodeLength = d3d_shaders::composite12.size;
    result = device->CreateComputePipelineState(
        &pipeline_description,
        IID_PPV_ARGS(&resources->composite_pipeline)
    );
    if (FAILED(result)) {
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::create_pipeline)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=create_pipeline hr=0x%08X",
                static_cast<unsigned>(result)
            );
        }
        release_resources(resources);
        return nullptr;
    }
    return resources;
}

void collect_resources() noexcept {
    for (auto** link = &resource_list; *link;) {
        auto* current = *link;
        current->lifetime.collect();
        if (current->lifetime.empty() && !current->active_evaluations) {
            if (current->retired) {
                *link = current->next;
                release_resources(current);
                continue;
            }
            current->next_descriptor_set = 0;
            for (auto& resource : current->colors) resource.Reset();
            for (auto& resource : current->outputs) resource.Reset();
            for (auto& resource : current->exposures) resource.Reset();
        }
        link = &current->next;
    }
}

[[nodiscard]] D3D12Resources* find_or_create_resources(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Device* const device,
    ID3D12Resource* const game_output,
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    const std::size_t capacity = resource_cache_capacity
) noexcept {
    // Fail closed before allocating or recording work without reliable tracking.
    if (!ensure_dlss_nr_recording(command_list)) return nullptr;
    const auto output_description = game_output->GetDesc();
    if (!plan_d3d12_output(output_description, output_width, output_height).compatible) return nullptr;
    const auto format = output_description.Format;
    collect_resources();
    for (auto* current = resource_list; current != nullptr;
         current = current->next) {
        if (!current->retired && !current->active_evaluations &&
            current->next_descriptor_set < descriptor_set_count &&
            (current->lifetime.empty() || current->lifetime.contains(command_list)) &&
            current->device == device &&
            current->output_width == output_width &&
            current->output_height == output_height &&
            current->output_format == format) {
            if (!current->lifetime.record(command_list)) return nullptr;
            current->last_used = ++resource_use_sequence;
            ++current->active_evaluations;
            return current;
        }
    }
    // Never block the render thread or evict a live GPU allocation. When all
    // entries are pinned, leave this evaluation to the original DLSS path.
    std::size_t count{};
    D3D12Resources** oldest_link{};
    for (auto** link = &resource_list; *link; link = &(*link)->next) {
        ++count;
        auto* current = *link;
        if (current->lifetime.empty() && !current->active_evaluations &&
            (!oldest_link || current->last_used < (*oldest_link)->last_used)) oldest_link = link;
    }
    if (count >= capacity) {
        if (!oldest_link) {
            static std::atomic<unsigned> exhausted{};const auto n=++exhausted;
            if(n<=8||n%300==0)trace_event("D3D12 composite pool exhausted entries=%zu capacity=%zu requested=%ux%u command=%p; keeping native DLSS",count,capacity,output_width,output_height,command_list);
            return nullptr;
        }
        auto* oldest = *oldest_link;
        *oldest_link = oldest->next;
        release_resources(oldest);
    }
    auto* const created = create_resources(
        device,
        game_output,
        output_width,
        output_height
    );
    if (created != nullptr) {
        if (!created->lifetime.record(command_list)) {
            release_resources(created);
            return nullptr;
        }
        ++created->active_evaluations;
        created->last_used = ++resource_use_sequence;
        created->next = resource_list;
        resource_list = created;
    }
    return created;
}

[[nodiscard]] ID3D12Resource* get_resource(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    ID3D12Resource* resource{};
    return parameters != nullptr &&
            ngx_succeeded(parameters->Get(name, &resource))
        ? resource
        : nullptr;
}

[[nodiscard]] bool texture_region_fits(
    ID3D12Resource* const resource,
    const std::uint32_t x,
    const std::uint32_t y,
    const std::uint32_t width,
    const std::uint32_t height
) noexcept {
    if (resource == nullptr || width == 0U || height == 0U) return false;
    const auto description = resource->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        return false;
    }
    return static_cast<std::uint64_t>(x) + width <= description.Width &&
        static_cast<std::uint64_t>(y) + height <= description.Height;
}

void transition_resource(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const resource,
    const D3D12_RESOURCE_STATES before,
    const D3D12_RESOURCE_STATES after,
    const UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
) noexcept {
    if (command_list == nullptr || resource == nullptr || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = subresource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    command_list->ResourceBarrier(1U, &barrier);
}

void insert_uav_barrier(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const resource
) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    command_list->ResourceBarrier(1U, &barrier);
}

}  // namespace

struct D3D12Evaluation {
    bool base_only{};
    D3D12Resources* resources{};
    ID3D12Resource* original_output{};
    ID3D12Resource* composite_color{};
    D3D12_RESOURCE_STATES color_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    D3D12_RESOURCE_STATES output_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    ~D3D12Evaluation() { if (resources) --resources->active_evaluations; }
    std::uint32_t original_width{};
    std::uint32_t original_height{};
    std::uint32_t original_out_width{};
    std::uint32_t original_out_height{};
    std::uint32_t original_output_subrects{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t composite_input_width{};
    std::uint32_t composite_input_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t color_x{};
    std::uint32_t color_y{};
    std::uint32_t depth_x{};
    std::uint32_t depth_y{};
    std::uint32_t motion_x{};
    std::uint32_t motion_y{};
    std::uint32_t output_x{};
    std::uint32_t output_y{};
    std::uint32_t composite_x{};
    std::uint32_t composite_y{};
    std::uint32_t dlss_source_x{};
    std::uint32_t dlss_source_y{};
    std::uint32_t reset{};
    CropGeometry crop{};
    bool align_reconstruction_grid{};
    FoveationCenter center{};
    float shape_width{};
    float shape_height{};
    float shape_offset_x{};
    float shape_offset_y{};
    float roundness{};
    float feather{};
    bool alignment_border{};
    DebugExposure exposure{};
    bool next_jump_visible{};
    float next_jump_offset_x{}, next_jump_offset_y{};
    float next_jump_width{}, next_jump_height{};
    FoveationMask mask{};
    bool gaze_reset{};
    bool low_res_motion{};
    std::uint64_t descriptor_offset{};
    bool diagnostic_trace{};
    std::uint64_t diagnostic_sequence{};
};

void skip_d3d12_history(const DlssViewId view_id) noexcept {
    std::lock_guard lock(canonical_views_mutex);
    if (auto* view = find_view(view_id)) view->has_crop = false;
}

D3D12Evaluation* prepare_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const NgxParameters* const parameters,
    const DlssViewId view_id,
    const Settings& settings
) noexcept {
    if (!settings.enabled) {
        skip_d3d12_history(view_id);
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::disabled
        );
        if (should_trace_prepare_rejection(D3D12PrepareProbe::disabled)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=disabled view=%llu",
                static_cast<unsigned long long>(view_id)
            );
        }
        return nullptr;
    }
    if (command_list == nullptr || parameters == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::invalid_arguments
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::invalid_arguments)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=invalid_arguments view=%llu "
                "command=%p parameters=%p",
                static_cast<unsigned long long>(view_id),
                command_list,
                parameters
            );
        }
        return nullptr;
    }

    auto* const color = get_resource(parameters, "Color");
    auto* const motion_vectors = get_resource(parameters, "MotionVectors");
    auto* const output = get_resource(parameters, "Output");
    const auto render_width = get_ui(parameters, "Width");
    const auto render_height = get_ui(parameters, "Height");
    const auto output_width = get_ui(parameters, "OutWidth");
    const auto output_height = get_ui(parameters, "OutHeight");
    if (color == nullptr || output == nullptr || color == output) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::missing_resources
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::missing_resources)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=missing_resources view=%llu "
                "color=%p motion=%p output=%p alias=%s",
                static_cast<unsigned long long>(view_id),
                color,
                motion_vectors,
                output,
                color != nullptr && color == output ? "yes" : "no"
            );
        }
        return nullptr;
    }
    if (render_width == 0U || render_height == 0U || output_width == 0U ||
        output_height == 0U) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::incompatible_contract
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::invalid_dimensions)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=invalid_dimensions view=%llu "
                "input=%ux%u output=%ux%u",
                static_cast<unsigned long long>(view_id),
                render_width,
                render_height,
                output_width,
                output_height
            );
        }
        return nullptr;
    }

    const auto color_x = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X");
    const auto color_y = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.Y");
    const auto output_x = get_ui(parameters, "DLSS.Output.Subrect.Base.X");
    const auto output_y = get_ui(parameters, "DLSS.Output.Subrect.Base.Y");
    auto effective_settings = settings_for_view(settings, view_id);
    CropGeometry crop{};
    bool gaze_reset{};
    FoveationCenter center{};
    const ScopedEyeIdentityInputs eye_identity_scope(view_id,
        eye_identity_subrects(parameters, render_width, render_height, output_width, output_height),
        eye_identity_ngx_projection(parameters));
    if (!calculate_coordinated_crop(
            settings,
            view_id,
            output,
            render_width,
            render_height,
            output_width,
            output_height,
            output_x,
            output_y,
            crop,
            gaze_reset, nullptr, &center
        )) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::incompatible_contract
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::coordinated_crop)) {
            const auto description = output->GetDesc();
            trace_event(
                "[DEBUG-D3D12-PREP] reason=coordinated_crop view=%llu "
                "input=%ux%u output=%ux%u outputBase=%u,%u "
                "resource=%llux%u format=%u flags=0x%08X "
                "centerMode=%u fovea=%.3fx%.3f offset=%.3f,%.3f",
                static_cast<unsigned long long>(view_id),
                render_width,
                render_height,
                output_width,
                output_height,
                output_x,
                output_y,
                static_cast<unsigned long long>(description.Width),
                description.Height,
                static_cast<unsigned>(description.Format),
                static_cast<unsigned>(description.Flags),
                static_cast<unsigned>(settings.center_mode),
                settings.width,
                settings.height,
                settings.x_offset,
                settings.height_offset
            );
        }
        return nullptr;
    }
    if (uses_coordinated_center(settings)) {
        const auto offsets = foveation_offsets_from_geometry(
            crop, render_width, render_height
        );
        effective_settings.x_offset = offsets.x;
        effective_settings.height_offset = offsets.y;
        if (settings.eye_independent_coverage) {
            effective_settings.width = static_cast<float>(crop.input_width) / render_width;
            effective_settings.height = static_cast<float>(crop.input_height) / render_height;
        }
        apply_gaze_previews(effective_settings, view_id);
    }

    // The allocation may contain packed views or padding. Its dimensions only
    // validate the declared region; they cannot determine vector units.
    std::uint32_t motion_flags{};
    const bool motion_declared = try_get_ngx_integer_bits(
        parameters, "DLSS.Feature.Create.Flags", motion_flags);
    const auto motion_desc = motion_vectors ? motion_vectors->GetDesc() : D3D12_RESOURCE_DESC{};
    const auto motion_region = resolve_motion_region(motion_declared, motion_flags,
        motion_vectors && motion_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        motion_desc.Width, motion_desc.Height,
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X"),
        get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y"),
        crop, render_width, render_height, output_width, output_height, output_x, output_y);
    if (!motion_region.valid()) {
        skip_d3d12_history(view_id);
        diagnostic_note_state(DiagnosticApi::d3d12, DiagnosticState::incompatible_contract);
        static std::atomic<unsigned> rejected_regions{};
        const auto index = rejected_regions.fetch_add(1U, std::memory_order_relaxed);
        if (index < 16U || index % 300U == 0U)
            trace_event("D3D12 declared MV rejected view=%llu flags=0x%08X reason=%s",
                static_cast<unsigned long long>(view_id), motion_flags,
                motion_region_reason(motion_region.status));
        return nullptr;
    }

    ID3D12Device* device{};
    const auto device_result = command_list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(device_result) || device == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::invalid_arguments
        );
        if (should_trace_prepare_rejection(D3D12PrepareProbe::get_device)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=get_device view=%llu "
                "command=%p hr=0x%08X device=%p",
                static_cast<unsigned long long>(view_id),
                command_list,
                static_cast<unsigned>(device_result),
                device
            );
        }
        return nullptr;
    }
    std::lock_guard execution_lock(calibration12_execution_mutex());
    const auto reconstruction = supersampled_crop(crop, settings.center_supersampling);
    auto* const resources = find_or_create_resources(
        command_list,
        device,
        output,
        reconstruction.output_width,
        reconstruction.output_height,
        effective_settings.quad_view_mode?resource_cache_capacity*4:resource_cache_capacity
    );
    if (resources == nullptr) {
        device->Release();
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::resource_initialization_failed
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::resources_unavailable)) {
            const auto description = output->GetDesc();
            trace_event(
                "[DEBUG-D3D12-PREP] reason=resources_unavailable "
                "view=%llu device=%p output=%p crop=%ux%u "
                "format=%u flags=0x%08X",
                static_cast<unsigned long long>(view_id),
                device,
                output,
                crop.output_width,
                crop.output_height,
                static_cast<unsigned>(description.Format),
                static_cast<unsigned>(description.Flags)
            );
        }
        return nullptr;
    }

    auto* const evaluation = new (std::nothrow) D3D12Evaluation{};
    if (evaluation == nullptr) {
        --resources->active_evaluations;
        device->Release();
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::allocation_failed
        );
        if (should_trace_prepare_rejection(
                D3D12PrepareProbe::evaluation_allocation)) {
            trace_event(
                "[DEBUG-D3D12-PREP] reason=evaluation_allocation "
                "view=%llu crop=%ux%u->%ux%u",
                static_cast<unsigned long long>(view_id),
                crop.input_width,
                crop.input_height,
                crop.output_width,
                crop.output_height
            );
        }
        return nullptr;
    }
    evaluation->resources = resources;
    evaluation->original_output = output;
    evaluation->composite_color = color;
    evaluation->original_width = render_width;
    evaluation->original_height = render_height;
    evaluation->original_out_width = output_width;
    evaluation->original_out_height = output_height;
    evaluation->original_output_subrects = get_ui(
        parameters, "DLSS.Enable.Output.Subrects"
    );
    evaluation->render_width = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Width"
    );
    evaluation->render_height = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Height"
    );
    if (evaluation->render_width == 0U) {
        evaluation->render_width = render_width;
    }
    if (evaluation->render_height == 0U) {
        evaluation->render_height = render_height;
    }
    evaluation->composite_input_width = evaluation->render_width;
    evaluation->composite_input_height = evaluation->render_height;
    evaluation->output_width = output_width;
    evaluation->output_height = output_height;
    evaluation->color_x = color_x;
    evaluation->color_y = color_y;
    evaluation->depth_x = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
    evaluation->depth_y = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y");
    evaluation->motion_x = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
    evaluation->motion_y = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y");
    evaluation->output_x = output_x;
    evaluation->output_y = output_y;
    evaluation->composite_x = crop.output_base_x;
    evaluation->composite_y = crop.output_base_y;
    evaluation->dlss_source_x = 0U;
    evaluation->dlss_source_y = 0U;
    evaluation->reset = get_ui(parameters, "Reset");
    evaluation->crop = crop;
    evaluation->center = center;
    evaluation->shape_width = effective_settings.width;
    evaluation->shape_height = effective_settings.height;
    evaluation->shape_offset_x = effective_settings.x_offset;
    evaluation->shape_offset_y = effective_settings.height_offset;
    evaluation->roundness = effective_settings.roundness;
    evaluation->feather = effective_settings.transition_width;
    evaluation->alignment_border = effective_settings.alignment_border_enabled;
    evaluation->next_jump_visible = effective_settings.next_jump_visible;
    evaluation->next_jump_offset_x = effective_settings.next_jump_offset_x;
    evaluation->next_jump_offset_y = effective_settings.next_jump_offset_y;
    evaluation->next_jump_width = effective_settings.next_jump_width;
    evaluation->next_jump_height = effective_settings.next_jump_height;
    evaluation->mask = effective_settings.afw_mask;
    evaluation->gaze_reset = gaze_reset;

    const auto descriptor_set = resources->next_descriptor_set++;
    resources->colors[descriptor_set] = color;
    resources->outputs[descriptor_set] = output;
    evaluation->descriptor_offset =
        static_cast<std::uint64_t>(descriptor_set) * descriptors_per_set *
        resources->descriptor_size;

    auto cpu = resources->descriptors->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += evaluation->descriptor_offset;
    const auto color_description = color->GetDesc();
    const auto color_srv = d3d12_composite_srv(color_description.Format);
    device->CreateShaderResourceView(color, &color_srv, cpu);
    cpu.ptr += resources->descriptor_size;

    const auto dlss_srv = d3d12_composite_srv(resources->output_format);
    device->CreateShaderResourceView(resources->dlss_output, &dlss_srv, cpu);
    cpu.ptr += resources->descriptor_size;

    const auto output_uav = d3d12_composite_uav(resources->output_format);
    device->CreateUnorderedAccessView(output, nullptr, &output_uav, cpu);
    cpu.ptr += resources->descriptor_size;
    const bool hdr_output = resources->output_format == DXGI_FORMAT_R11G11B10_FLOAT ||
        resources->output_format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        resources->output_format == DXGI_FORMAT_R32G32B32A32_FLOAT;
    evaluation->exposure = hdr_output && debug_exposure_supported(debug_exposure) ? debug_exposure : DebugExposure{};
    resources->exposures[descriptor_set] = evaluation->exposure.texture;
    D3D12_SHADER_RESOURCE_VIEW_DESC exposure_srv{};
    exposure_srv.Format = evaluation->exposure.texture ? evaluation->exposure.texture->GetDesc().Format : DXGI_FORMAT_R32_FLOAT;
    exposure_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    exposure_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    exposure_srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(evaluation->exposure.texture, &exposure_srv, cpu);
    device->Release();

    auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
    mutable_parameters->Set("Output", resources->dlss_output);
    mutable_parameters->Set("Width", crop.input_width);
    mutable_parameters->Set("Height", crop.input_height);
    mutable_parameters->Set("OutWidth", reconstruction.output_width);
    mutable_parameters->Set("OutHeight", reconstruction.output_height);
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Width",
        crop.input_width
    );
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Height",
        crop.input_height
    );
    mutable_parameters->Set(
        "DLSS.Input.Color.Subrect.Base.X",
        color_x + crop.input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Color.Subrect.Base.Y",
        color_y + crop.input_base_y
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.X",
        evaluation->depth_x + crop.input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.Y",
        evaluation->depth_y + crop.input_base_y
    );
    evaluation->low_res_motion = motion_region.space == DeclaredMotionSpace::input;
    diagnostic_note_motion_vectors(DiagnosticApi::d3d12,
        static_cast<std::uint32_t>(motion_desc.Width), motion_desc.Height,
        evaluation->low_res_motion ? MotionVectorSpace::input : MotionVectorSpace::output);
    const auto sequence = direct_preparation_sequence.fetch_add(1U, std::memory_order_relaxed);
    if (sequence < 8U || sequence % 600U == 0U)
        trace_event("D3D12 declared MV view=%llu flags=0x%08X space=%s rect=%u,%u %ux%u",
            static_cast<unsigned long long>(view_id), motion_flags,
            evaluation->low_res_motion ? "input" : "output",
            motion_region.rectangle.x, motion_region.rectangle.y,
            motion_region.rectangle.width, motion_region.rectangle.height);
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.X", motion_region.rectangle.x);
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.Y", motion_region.rectangle.y);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.X", 0U);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.Y", 0U);
    mutable_parameters->Set("DLSS.Enable.Output.Subrects", 0);
    // The canonical backend owns history per NGX view and compares integer
    // crop geometry. Projected AFW widths can differ by a few float ULPs on
    // every eye switch while producing identical pixel dimensions. Comparing
    // those settings here discarded the entire center history every frame.
    // Shape-only changes affect compositing, not the reconstructed rectangle.
    if (gaze_reset) {
        mutable_parameters->Set("Reset", 1U);
    }
    diagnostic_note_crop(DiagnosticApi::d3d12, crop);
    // Remember the actual SR pixel-aligned rectangle. FG must not call the
    // gaze/crop solver a second time after SR already advanced its state.
    fg_sr_prepared(view_id,crop,output_width,output_height,output_x,output_y);
    return evaluation;
}

D3D12Evaluation* prepare_d3d12_streamline(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const color,
    ID3D12Resource* const output,
    const std::uint32_t render_width,
    const std::uint32_t render_height,
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    const std::uint32_t color_x,
    const std::uint32_t color_y,
    const std::uint32_t output_x,
    const std::uint32_t output_y,
    const DlssViewId view_id,
    const Settings& settings,
    const bool diagnostic_trace,
    const std::uint64_t diagnostic_sequence,
    const D3D12_RESOURCE_STATES color_state,
    const D3D12_RESOURCE_STATES output_state
) noexcept {
    if (!settings.enabled || command_list == nullptr || color == nullptr ||
        output == nullptr || color == output || render_width == 0U ||
        render_height == 0U || output_width == 0U || output_height == 0U ||
        static_cast<std::uint32_t>(color_state) == 0xFFFFFFFFU ||
        static_cast<std::uint32_t>(output_state) == 0xFFFFFFFFU) {
        return nullptr;
    }

    auto effective_settings = settings_for_view(settings, view_id);
    CropGeometry crop{};
    bool gaze_reset{};
    FoveationCenter center{};
    EyeIdentitySubrects eye_identity_rects{render_width, render_height, output_width, output_height,
        color_x, 0U, 0U, output_x, true}; // Streamline gives no depth or MV offsets here.
    const ScopedEyeIdentityInputs eye_identity_scope(view_id, eye_identity_rects);
    if (!calculate_coordinated_crop(
            settings,
            view_id,
            output,
            render_width,
            render_height,
            output_width,
            output_height,
            output_x,
            output_y,
            crop,
            gaze_reset, nullptr, &center
        )) {
        return nullptr;
    }
    if (uses_coordinated_center(settings)) {
        const auto offsets = foveation_offsets_from_geometry(
            crop, render_width, render_height
        );
        effective_settings.x_offset = offsets.x;
        effective_settings.height_offset = offsets.y;
        if (settings.eye_independent_coverage) {
            effective_settings.width = static_cast<float>(crop.input_width) / render_width;
            effective_settings.height = static_cast<float>(crop.input_height) / render_height;
        }
        apply_gaze_previews(effective_settings, view_id);
    }

    ID3D12Device* device{};
    if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) ||
        device == nullptr) {
        return nullptr;
    }
    std::lock_guard execution_lock(calibration12_execution_mutex());
    const auto reconstruction = supersampled_crop(crop, settings.center_supersampling);
    auto* const resources = find_or_create_resources(
        command_list,
        device,
        output,
        reconstruction.output_width,
        reconstruction.output_height,
        effective_settings.quad_view_mode?resource_cache_capacity*4:resource_cache_capacity
    );
    if (resources == nullptr) {
        device->Release();
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::resource_initialization_failed
        );
        return nullptr;
    }

    auto* const evaluation = new (std::nothrow) D3D12Evaluation{};
    if (evaluation == nullptr) {
        --resources->active_evaluations;
        device->Release();
        diagnostic_note_state(
            DiagnosticApi::d3d12,
            DiagnosticState::allocation_failed
        );
        return nullptr;
    }
    evaluation->resources = resources;
    evaluation->original_output = output;
    evaluation->composite_color = color;
    evaluation->color_state = color_state;
    evaluation->output_state = output_state;
    evaluation->render_width = render_width;
    evaluation->render_height = render_height;
    evaluation->composite_input_width = render_width;
    evaluation->composite_input_height = render_height;
    evaluation->output_width = output_width;
    evaluation->output_height = output_height;
    evaluation->color_x = color_x;
    evaluation->color_y = color_y;
    evaluation->output_x = output_x;
    evaluation->output_y = output_y;
    evaluation->composite_x = crop.output_base_x;
    evaluation->composite_y = crop.output_base_y;
    evaluation->dlss_source_x = 0U;
    evaluation->dlss_source_y = 0U;
    evaluation->crop = crop;
    evaluation->center = center;
    evaluation->shape_width = effective_settings.width;
    evaluation->shape_height = effective_settings.height;
    evaluation->shape_offset_x = effective_settings.x_offset;
    evaluation->shape_offset_y = effective_settings.height_offset;
    evaluation->roundness = effective_settings.roundness;
    evaluation->feather = effective_settings.transition_width;
    evaluation->alignment_border = effective_settings.alignment_border_enabled;
    evaluation->next_jump_visible = effective_settings.next_jump_visible;
    evaluation->next_jump_offset_x = effective_settings.next_jump_offset_x;
    evaluation->next_jump_offset_y = effective_settings.next_jump_offset_y;
    evaluation->next_jump_width = effective_settings.next_jump_width;
    evaluation->next_jump_height = effective_settings.next_jump_height;
    evaluation->mask = effective_settings.afw_mask;
    evaluation->gaze_reset = gaze_reset;
    evaluation->diagnostic_trace = diagnostic_trace;
    evaluation->diagnostic_sequence = diagnostic_sequence;

    const auto descriptor_set = resources->next_descriptor_set++;
    resources->colors[descriptor_set] = color;
    resources->outputs[descriptor_set] = output;
    evaluation->descriptor_offset =
        static_cast<std::uint64_t>(descriptor_set) * descriptors_per_set *
        resources->descriptor_size;

    auto cpu = resources->descriptors->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += evaluation->descriptor_offset;
    const auto color_description = color->GetDesc();
    const auto color_srv = d3d12_composite_srv(color_description.Format);
    device->CreateShaderResourceView(color, &color_srv, cpu);
    cpu.ptr += resources->descriptor_size;

    const auto dlss_srv = d3d12_composite_srv(resources->output_format);
    device->CreateShaderResourceView(resources->dlss_output, &dlss_srv, cpu);
    cpu.ptr += resources->descriptor_size;

    const auto output_uav = d3d12_composite_uav(resources->output_format);
    device->CreateUnorderedAccessView(output, nullptr, &output_uav, cpu);
    cpu.ptr += resources->descriptor_size;
    const bool hdr_output = resources->output_format == DXGI_FORMAT_R11G11B10_FLOAT ||
        resources->output_format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        resources->output_format == DXGI_FORMAT_R32G32B32A32_FLOAT;
    evaluation->exposure = hdr_output && debug_exposure_supported(debug_exposure) ? debug_exposure : DebugExposure{};
    resources->exposures[descriptor_set] = evaluation->exposure.texture;
    D3D12_SHADER_RESOURCE_VIEW_DESC exposure_srv{};
    exposure_srv.Format = evaluation->exposure.texture ? evaluation->exposure.texture->GetDesc().Format : DXGI_FORMAT_R32_FLOAT;
    exposure_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    exposure_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    exposure_srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(evaluation->exposure.texture, &exposure_srv, cpu);
    device->Release();

    diagnostic_note_activation(DiagnosticApi::d3d12, crop);
    fg_sr_prepared(view_id,crop,output_width,output_height,output_x,output_y);
    return evaluation;
}

CropGeometry d3d12_reconstruction_crop(const D3D12Evaluation* evaluation) noexcept {
    if (!evaluation || !evaluation->resources) return {};
    auto result = evaluation->crop;
    result.output_width = evaluation->resources->output_width;
    result.output_height = evaluation->resources->output_height;
    return result;
}

ID3D12Resource* d3d12_private_output(
    const D3D12Evaluation* const evaluation
) noexcept {
    return evaluation == nullptr || evaluation->resources == nullptr
        ? nullptr
        : evaluation->resources->dlss_output;
}

void d3d12_align_reconstruction_grid(D3D12Evaluation* evaluation) noexcept {
    if (evaluation) evaluation->align_reconstruction_grid=true;
}

bool compose_d3d12_peripheral_view(ID3D12GraphicsCommandList* list, ID3D12Resource* source,
    ID3D12Resource* output,unsigned width,unsigned height,unsigned x,unsigned y,
    DlssViewId view,const Settings& settings) noexcept {
    if(!source)return false;
    const auto desc=source->GetDesc();
    auto* evaluation=prepare_d3d12_streamline(list,source,output,unsigned(desc.Width),desc.Height,
        width,height,0,0,x,y,view,settings,false,0);
    if(!evaluation)return false;
    // Reuse the tracked composite descriptors and bilinear expansion. A zero
    // rectangle guarantees the shader never samples the unused center scratch.
    evaluation->base_only=true;
    finish_d3d12_streamline(list,evaluation,true);
    return true;
}

bool d3d12_set_composite_base(
    D3D12Evaluation* const evaluation,
    ID3D12Resource* const low_resolution_color,
    const std::uint32_t input_base_x,
    const std::uint32_t input_base_y
) noexcept {
    std::lock_guard execution_lock(calibration12_execution_mutex());
    if (evaluation == nullptr || evaluation->resources == nullptr ||
        low_resolution_color == nullptr) {
        return false;
    }
    const auto description = low_resolution_color->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        description.MipLevels != 1U || description.DepthOrArraySize != 1U ||
        description.Format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    auto* const resources = evaluation->resources;
    auto cpu = resources->descriptors->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += evaluation->descriptor_offset;
    const auto srv = d3d12_composite_srv(description.Format);
    resources->device->CreateShaderResourceView(
        low_resolution_color,
        &srv,
        cpu
    );
    const auto slot = evaluation->descriptor_offset / (descriptors_per_set * resources->descriptor_size);
    resources->colors[slot] = low_resolution_color;
    evaluation->composite_color = low_resolution_color;
    // Peripheral reconstruction leaves its private output shader-readable.
    evaluation->color_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    evaluation->color_x = input_base_x;
    evaluation->color_y = input_base_y;
    evaluation->composite_input_width = static_cast<std::uint32_t>(
        description.Width
    );
    evaluation->composite_input_height = description.Height;
    return true;
}

CropGeometry d3d12_evaluation_crop(
    const D3D12Evaluation* const evaluation
) noexcept {
    return evaluation == nullptr ? CropGeometry{} : evaluation->crop;
}

FoveationCenter d3d12_evaluation_center(const D3D12Evaluation* evaluation) noexcept {
    return evaluation ? evaluation->center : FoveationCenter{};
}

bool d3d12_evaluation_gaze_reset(
    const D3D12Evaluation* const evaluation
) noexcept {
    return evaluation != nullptr && evaluation->gaze_reset;
}

bool d3d12_evaluation_low_res_motion(const D3D12Evaluation* evaluation) noexcept {
    return evaluation != nullptr && evaluation->low_res_motion;
}

void finish_d3d12(
    ID3D12GraphicsCommandList* const command_list,
    const NgxParameters* const parameters,
    D3D12Evaluation* const evaluation,
    const NgxResult result
) noexcept {
    std::lock_guard execution_lock(calibration12_execution_mutex());
    if (evaluation == nullptr) {
        return;
    }

    if (parameters != nullptr) {
        auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
        mutable_parameters->Set("Output", evaluation->original_output);
        mutable_parameters->Set("Width", evaluation->original_width);
        mutable_parameters->Set("Height", evaluation->original_height);
        mutable_parameters->Set("OutWidth", evaluation->original_out_width);
        mutable_parameters->Set("OutHeight", evaluation->original_out_height);
        mutable_parameters->Set(
            "DLSS.Render.Subrect.Dimensions.Width",
            evaluation->render_width
        );
        mutable_parameters->Set(
            "DLSS.Render.Subrect.Dimensions.Height",
            evaluation->render_height
        );
        mutable_parameters->Set(
            "DLSS.Input.Color.Subrect.Base.X",
            evaluation->color_x
        );
        mutable_parameters->Set(
            "DLSS.Input.Color.Subrect.Base.Y",
            evaluation->color_y
        );
        mutable_parameters->Set(
            "DLSS.Input.Depth.Subrect.Base.X",
            evaluation->depth_x
        );
        mutable_parameters->Set(
            "DLSS.Input.Depth.Subrect.Base.Y",
            evaluation->depth_y
        );
        mutable_parameters->Set(
            "DLSS.Input.MV.Subrect.Base.X",
            evaluation->motion_x
        );
        mutable_parameters->Set(
            "DLSS.Input.MV.Subrect.Base.Y",
            evaluation->motion_y
        );
        mutable_parameters->Set(
            "DLSS.Output.Subrect.Base.X",
            evaluation->output_x
        );
        mutable_parameters->Set(
            "DLSS.Output.Subrect.Base.Y",
            evaluation->output_y
        );
        mutable_parameters->Set(
            "DLSS.Enable.Output.Subrects",
            evaluation->original_output_subrects
        );
        mutable_parameters->Set("Reset", evaluation->reset);
    }

    if (command_list != nullptr && ngx_succeeded(result)) {
        auto* const resources = evaluation->resources;
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite UAV barrier begin",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                )
            );
        }
        insert_uav_barrier(command_list, resources->dlss_output);
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite scratch transition begin",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                )
            );
        }
        transition_resource(
            command_list,
            resources->dlss_output,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        );
        // The views address mip 0, array slice 0 only. Preserve the caller's
        // declared states on that subresource and leave other slices untouched.
        transition_resource(command_list, evaluation->composite_color,
            evaluation->color_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 0U);
        transition_resource(command_list, evaluation->original_output,
            evaluation->output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0U);
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite descriptor/root binding begin",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                )
            );
        }

        CompositeConstants constants{
            {evaluation->output_width, evaluation->output_height},
            {evaluation->output_x, evaluation->output_y},
            {evaluation->color_x, evaluation->color_y},
            {
                evaluation->composite_input_width,
                evaluation->composite_input_height,
            },
            {
                evaluation->composite_x,
                evaluation->composite_y,
            },
            {evaluation->crop.output_width, evaluation->crop.output_height},
            evaluation->shape_width,
            evaluation->shape_height,
            evaluation->shape_offset_x,
            evaluation->shape_offset_y,
            evaluation->roundness,
            evaluation->feather,
            {
                evaluation->dlss_source_x,
                evaluation->dlss_source_y,
            },
            evaluation->alignment_border ? 1U : 0U,
            evaluation->next_jump_offset_x, evaluation->next_jump_offset_y,
            evaluation->next_jump_visible ? 1U : 0U,
            evaluation->next_jump_width, evaluation->next_jump_height,
            evaluation->mask.count, evaluation->exposure.texture ? evaluation->exposure.pre / evaluation->exposure.scale : 0.F, {},
        };
        if(evaluation->base_only)constants.rect_size[0]=constants.rect_size[1]=0;
        std::memcpy(constants.mask_bounds, evaluation->mask.bounds, sizeof(constants.mask_bounds));
        if (evaluation->align_reconstruction_grid) {
            // Map full-frame output pixel edges through the original render
            // grid into the private reconstruction. Integer RectBase/RectSize
            // bound the dispatch; they must not redefine the sampling phase.
            const auto& c=evaluation->crop;
            const double rx=double(evaluation->render_width)/evaluation->output_width;
            const double ry=double(evaluation->render_height)/evaluation->output_height;
            const double sx=double(resources->output_width)/c.input_width;
            const double sy=double(resources->output_height)/c.input_height;
            constants.reconstruction_grid[0]=float(rx*sx);
            constants.reconstruction_grid[1]=float(ry*sy);
            constants.reconstruction_grid[2]=float(((double(c.output_base_x)-evaluation->output_x)*rx-c.input_base_x)*sx);
            constants.reconstruction_grid[3]=float(((double(c.output_base_y)-evaluation->output_y)*ry-c.input_base_y)*sy);
        }

        ID3D12DescriptorHeap* heaps[] = {resources->descriptors};
        command_list->SetDescriptorHeaps(1U, heaps);
        command_list->SetComputeRootSignature(resources->root_signature);
        command_list->SetPipelineState(resources->composite_pipeline);
        auto gpu = resources->descriptors->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += evaluation->descriptor_offset;
        command_list->SetComputeRootDescriptorTable(0U, gpu);
        gpu.ptr += static_cast<std::uint64_t>(2U) * resources->descriptor_size;
        command_list->SetComputeRootDescriptorTable(1U, gpu);
        command_list->SetComputeRoot32BitConstants(
            2U,
            48U,
            &constants,
            0U
        );
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite dispatch begin groups=%ux%u",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                ),
                (evaluation->output_width + 15U) / 16U,
                (evaluation->output_height + 15U) / 16U
            );
        }
        if (evaluation->exposure.texture) transition_resource(command_list, evaluation->exposure.texture, evaluation->exposure.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        command_list->Dispatch(
            (evaluation->output_width + 15U) / 16U,
            (evaluation->output_height + 15U) / 16U,
            1U
        );
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite dispatch recorded",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                )
            );
        }
        insert_uav_barrier(command_list, evaluation->original_output);
        if (evaluation->exposure.texture) transition_resource(command_list, evaluation->exposure.texture,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, evaluation->exposure.state);
        transition_resource(command_list, evaluation->original_output,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, evaluation->output_state, 0U);
        transition_resource(command_list, evaluation->composite_color,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, evaluation->color_state, 0U);
        transition_resource(
            command_list,
            resources->dlss_output,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        );
        if (evaluation->diagnostic_trace) {
            trace_event(
                "SL eval=%llu composite barriers complete",
                static_cast<unsigned long long>(
                    evaluation->diagnostic_sequence
                )
            );
        }
    }
    delete evaluation;
}


void finish_d3d12_streamline(
    ID3D12GraphicsCommandList* const command_list,
    D3D12Evaluation* const evaluation,
    const bool succeeded
) noexcept {
    finish_d3d12(
        command_list,
        nullptr,
        evaluation,
        succeeded ? 0U : 0xBAD00000U
    );
}

NgxResult evaluate_d3d12_backend(
    ID3D12GraphicsCommandList* const command_list,
    const DlssFrameContract& contract,
    const D3D12DlssInputs& inputs,
    NgxParameters* const parameters,
    const CropGeometry& crop,
    const D3D12BackendCallbacks& callbacks,
    D3D12BackendTiming* const timing,
    const CropGeometry* const display_crop
) noexcept {
    if (command_list == nullptr || parameters == nullptr ||
        inputs.color == nullptr || inputs.depth == nullptr ||
        inputs.motion_vectors == nullptr || inputs.output == nullptr ||
        callbacks.create_feature == nullptr ||
        callbacks.evaluate_feature == nullptr ||
        callbacks.release_feature == nullptr || contract.view_id == 0U ||
        crop.input_width == 0U || crop.input_height == 0U ||
        crop.output_width < 32U || crop.output_height < 32U) {
        const auto rejection_sequence = canonical_rejection_sequence.fetch_add(
            1U, std::memory_order_relaxed
        );
        if (rejection_sequence < 16U || rejection_sequence % 300U == 0U) {
            trace_event(
                "D3D12 canonical rejected seq=%llu cmd=%p params=%p "
                "color=%p depth=%p mv=%p output=%p create=%p eval=%p "
                "release=%p view=%llu crop=%ux%u->%ux%u",
                static_cast<unsigned long long>(rejection_sequence),
                command_list,
                parameters,
                inputs.color,
                inputs.depth,
                inputs.motion_vectors,
                inputs.output,
                reinterpret_cast<void*>(callbacks.create_feature),
                reinterpret_cast<void*>(callbacks.evaluate_feature),
                reinterpret_cast<void*>(callbacks.release_feature),
                static_cast<unsigned long long>(contract.view_id),
                crop.input_width,
                crop.input_height,
                crop.output_width,
                crop.output_height
            );
        }
        return 0xBAD00005U;
    }

    const auto saved = capture_parameters(parameters);
    parameters->Set("Color", inputs.color);
    parameters->Set("Depth", inputs.depth);
    parameters->Set("MotionVectors", inputs.motion_vectors);
    if (inputs.exposure != nullptr) parameters->Set("ExposureTexture", inputs.exposure);
    parameters->Set("Output", inputs.output);
    parameters->Set("Width", crop.input_width);
    parameters->Set("Height", crop.input_height);
    parameters->Set("OutWidth", crop.output_width);
    parameters->Set("OutHeight", crop.output_height);
    parameters->Set("DLSS.Render.Subrect.Dimensions.Width", crop.input_width);
    parameters->Set("DLSS.Render.Subrect.Dimensions.Height", crop.input_height);
    parameters->Set("DLSS.Input.Color.Subrect.Base.X", inputs.color_base_x);
    parameters->Set("DLSS.Input.Color.Subrect.Base.Y", inputs.color_base_y);
    parameters->Set("DLSS.Input.Depth.Subrect.Base.X", inputs.depth_base_x);
    parameters->Set("DLSS.Input.Depth.Subrect.Base.Y", inputs.depth_base_y);
    parameters->Set("DLSS.Input.MV.Subrect.Base.X", inputs.mv_base_x);
    parameters->Set("DLSS.Input.MV.Subrect.Base.Y", inputs.mv_base_y);
    parameters->Set("DLSS.Output.Subrect.Base.X", inputs.output_base_x);
    parameters->Set("DLSS.Output.Subrect.Base.Y", inputs.output_base_y);
    parameters->Set("DLSS.Enable.Output.Subrects", 0);

    NgxResult result = 0xBAD00005U;
    {
        std::lock_guard lock(canonical_views_mutex);
        auto* view = find_view(contract.view_id);
        if (view == nullptr) {
            canonical_views.push_back(CanonicalViewState{});
            view = &canonical_views.back();
            view->view_id = contract.view_id;
        }

        const bool pack_motion = inputs.fix_motion_blur &&
            contract.feature_id == 1U && contract.motion_vectors_low_res;
        auto key = make_key(contract, crop, parameters);
        key.fix_motion_blur = pack_motion;
        const bool key_changed = !view->has_key || !same_key(view->key, key);
        const bool crop_changed = !view->has_crop ||
            std::memcmp(&view->last_crop, &crop, sizeof(crop)) != 0;
        if (key_changed && view->private_handle != nullptr &&
            view->release_feature != nullptr) {
            static_cast<void>(view->release_feature(view->private_handle));
            view->private_handle = nullptr;
        }

        bool motion_reset = !view->has_crop;
        const auto& source_crop = display_crop ? *display_crop : crop;
        const bool resize_motion = !contract.motion_vectors_low_res &&
            (source_crop.output_width != crop.output_width || source_crop.output_height != crop.output_height);
        CropMotionOffset offset{};
        bool correct_motion{};
        bool motion_corrected{};
        bool motion_ready = true;
        if (!contract.reset && !key_changed && view->has_crop && crop_changed &&
            contract.preserve_history_on_crop_move) {
            correct_motion = crop_motion_offset(view->last_crop, crop, contract.motion_vectors_low_res,
                contract.motion_vector_scale_x, contract.motion_vector_scale_y, offset);
            if (!correct_motion) { motion_reset = true; offset = {}; }
        }
        const auto begin_timing = [&] {
            if (timing && timing->query_heap && timing->write_begin_timestamp)
                command_list->EndQuery(timing->query_heap, D3D12_QUERY_TYPE_TIMESTAMP, timing->begin_query_index);
        };
        const auto prepare_motion = [&] {
            ID3D12Resource* prepared{};
            if (resize_motion || correct_motion) {
                prepared = prepare_crop_motion12(command_list, inputs.motion_vectors,
                    inputs.mv_base_x, inputs.mv_base_y,
                    contract.motion_vectors_low_res ? crop.input_width : source_crop.output_width,
                    contract.motion_vectors_low_res ? crop.input_height : source_crop.output_height, offset,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    contract.motion_vectors_low_res ? crop.input_width : crop.output_width,
                    contract.motion_vectors_low_res ? crop.input_height : crop.output_height);
                motion_corrected = prepared != nullptr;
            } else if (pack_motion) {
                prepared = prepare_crop_texture12(command_list, inputs.motion_vectors,
                    inputs.mv_base_x, inputs.mv_base_y, crop.input_width, crop.input_height);
            } else return;
            if (prepared) {
                parameters->Set("MotionVectors", prepared);
                parameters->Set("DLSS.Input.MV.Subrect.Base.X", 0U);
                parameters->Set("DLSS.Input.MV.Subrect.Base.Y", 0U);
            } else {
                motion_reset = true;
                motion_ready = !resize_motion && !pack_motion;
            }
        };
        // Supply packed vectors at creation as well as evaluation. A moving
        // crop's existing correction pass already produces zero-origin vectors,
        // so the compatibility option never needs a second copy/dispatch.
        if (pack_motion) { begin_timing(); prepare_motion(); }

        if (view->private_handle == nullptr) {
            NgxHandle* created{};
            result = callbacks.create_feature(
                command_list,
                contract.feature_id,
                parameters,
                &created
            );
            trace_event(
                "D3D12 canonical create view=%llu feature=%u "
                "input=%ux%u output=%ux%u flags=0x%08X quality=%u motionBlurFix=%u "
                "result=0x%08X handle=%p",
                static_cast<unsigned long long>(contract.view_id),
                contract.feature_id,
                crop.input_width,
                crop.input_height,
                crop.output_width,
                crop.output_height,
                contract.create_flags,
                contract.perf_quality,
                pack_motion,
                result,
                created
            );
            if (ngx_succeeded(result) && created != nullptr) {
                view->private_handle = created;
                view->key = key;
                view->has_key = true;
                view->release_feature = callbacks.release_feature;
            } else if (ngx_succeeded(result)) {
                result = 0xBAD00005U;
            }
        }

        if (view->private_handle != nullptr) {
            if (!pack_motion) { begin_timing(); prepare_motion(); }
            if (contract.reset || key_changed || motion_reset ||
                (crop_changed && !contract.preserve_history_on_crop_move)) {
                parameters->Set("Reset", 1);
            }
            // Record the actual NGX reset after every source of invalidation.
            // The coordinator's gaze reset alone cannot describe SR history.
            const bool actual_reset = read_int(parameters, "Reset") != 0;
            ++view->evaluations;
            view->resets += actual_reset;
            view->motion_corrections += motion_corrected;
            if (view->evaluations <= 8 || view->evaluations % 300 <= 1)
                trace_event("D3D12 canonical history view=%llu calls=%llu resets=%llu corrections=%llu "
                    "reset=%u requested=%u keyChanged=%u motionReset=%u cropChanged=%u corrected=%u "
                    "crop=%ux%u@%u,%u offset=%.6f,%.6f mvScale=%.6f,%.6f",
                    static_cast<unsigned long long>(contract.view_id),
                    static_cast<unsigned long long>(view->evaluations),
                    static_cast<unsigned long long>(view->resets),
                    static_cast<unsigned long long>(view->motion_corrections),
                    actual_reset, contract.reset, key_changed, motion_reset, crop_changed, motion_corrected,
                    crop.output_width, crop.output_height, crop.output_base_x, crop.output_base_y,
                    offset.x, offset.y, contract.motion_vector_scale_x, contract.motion_vector_scale_y);
            result = motion_ready ? callbacks.evaluate_feature(
                command_list,
                view->private_handle,
                parameters,
                nullptr
            ) : 0xBAD00005U;
            if (timing != nullptr && timing->query_heap != nullptr) {
                command_list->EndQuery(
                    timing->query_heap,
                    D3D12_QUERY_TYPE_TIMESTAMP,
                    timing->end_query_index
                );
                timing->sr_timestamp_written = true;
            }
            if (!ngx_succeeded(result)) {
                const auto failure_sequence =
                    canonical_failure_sequence.fetch_add(
                        1U, std::memory_order_relaxed
                    );
                if (failure_sequence < 16U || failure_sequence % 300U == 0U) {
                    const auto mv_description = inputs.motion_vectors->GetDesc();
                    trace_event(
                        "D3D12 canonical evaluate FAILED seq=%llu "
                        "view=%llu result=0x%08X flags=0x%08X "
                        "crop=%ux%u->%ux%u mv=%llux%u mvBase=%u,%u "
                        "colorBase=%u,%u depthBase=%u,%u",
                        static_cast<unsigned long long>(failure_sequence),
                        static_cast<unsigned long long>(contract.view_id),
                        result,
                        contract.create_flags,
                        crop.input_width,
                        crop.input_height,
                        crop.output_width,
                        crop.output_height,
                        static_cast<unsigned long long>(mv_description.Width),
                        mv_description.Height,
                        inputs.mv_base_x,
                        inputs.mv_base_y,
                        inputs.color_base_x,
                        inputs.color_base_y,
                        inputs.depth_base_x,
                        inputs.depth_base_y
                    );
                }
            }
            view->last_crop = crop;
            view->has_crop = ngx_succeeded(result);
        }
    }

    restore_parameters(parameters, saved);
    return result;
}

void release_d3d12_view(const DlssViewId view_id) noexcept {
    NgxHandle* handle{};
    D3D12ReleaseFeatureFn release{};
    {
        std::lock_guard lock(canonical_views_mutex);
        for (auto iterator = canonical_views.begin();
             iterator != canonical_views.end(); ++iterator) {
            if (iterator->view_id != view_id) continue;
            handle = iterator->private_handle;
            release = iterator->release_feature;
            canonical_views.erase(iterator);
            break;
        }
    }
    if (handle != nullptr && release != nullptr) {
        static_cast<void>(release(handle));
    }
    release_dlss_nr_view(view_id);
}

void collect_d3d12_resources() noexcept {
    std::lock_guard execution_lock(calibration12_execution_mutex());
    collect_resources();
}

void release_d3d12_resources() noexcept {
    release_crop_motion12();
    for (;;) {
        DlssViewId view_id{};
        {
            std::lock_guard lock(canonical_views_mutex);
            if (canonical_views.empty()) break;
            view_id = canonical_views.front().view_id;
        }
        release_d3d12_view(view_id);
    }

    release_peripheral_dlaa_resources();

    std::lock_guard execution_lock(calibration12_execution_mutex());
    for (auto* current = resource_list; current; current = current->next) {
        current->retired = true;
    }
    collect_resources();

}

}  // namespace cheeky::foveated_dlss
