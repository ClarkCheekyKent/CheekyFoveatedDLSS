#include "backend.hpp"
#include "runtime.hpp"
#include "d3d_shaders.hpp"
#include "diagnostics.hpp"
#include "gaze_foveation.hpp"
#include "eye_identity_gpu.hpp"
#include "eye_identity_ngx.hpp"
#include "crop_motion.hpp"
#include "d3d11_write_bindings.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>

namespace cheeky::foveated_dlss {

using D3D11CreateFeatureFn = NgxResult (*)(
    ID3D11DeviceContext*,
    std::uint32_t,
    NgxParameters*,
    NgxHandle**
);
using D3D11ReleaseFeatureFn = NgxResult (*)(NgxHandle*);

namespace {

constexpr UINT constant_buffer_size = 128U;
constexpr std::uint32_t dlss_feature_flag_mv_low_res = 1U << 1U;

struct FoveatedConstants {
    std::uint32_t output_size[2];
    std::uint32_t output_origin[2];
    std::uint32_t input_base[2];
    std::uint32_t input_size[2];
    std::uint32_t rect_base[2];
    std::uint32_t rect_size[2];
    float shape_width;
    float shape_height;
    float shape_offset_x;
    float shape_offset_y;
    float shape_roundness;
    float feather;
    std::uint32_t dlss_origin[2];
    std::uint32_t show_alignment_border;
    float next_jump_offset_x;
    float next_jump_offset_y;
    std::uint32_t show_next_jump;
    std::uint32_t nr_base[2], nr_size[2];
    float nr_roundness;
    std::uint32_t show_nr_border;
    std::uint32_t nr_padding[2];
};

static_assert(sizeof(FoveatedConstants) == 32U * sizeof(std::uint32_t));

struct ResourceSet {
    ID3D11DeviceContext* context{};
    ID3D11Texture2D* dlss_output{};
    ID3D11ShaderResourceView* dlss_srv{};
    ID3D11ComputeShader* composite_shader{};
    ID3D11Buffer* constant_buffer{};
    D3D11_TEXTURE2D_DESC game_output_desc{};
    std::uint32_t private_width{};
    std::uint32_t private_height{};
    std::uint64_t last_used{};
};

struct PrivateFeatureKey {
    std::uint32_t feature{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t perf_quality{};
    std::uint32_t create_flags{};
    std::array<std::uint32_t, 6U> presets{};
    bool packed_motion{};
};

struct FeatureState {
    const NgxHandle* game_handle{};
    std::uint32_t feature{};
    D3D11CreateFeatureFn create_feature{};
    D3D11ReleaseFeatureFn release_feature{};
    NgxHandle* private_handle{};
    NgxOutputExtent output{};
    PrivateFeatureKey private_key{};
    CropGeometry last_crop{};
    bool has_private_key{};
    bool has_last_crop{};
    CropGeometry history_crop{};
    bool has_history_crop{};
};

std::mutex resources_mutex;
std::deque<ResourceSet> resource_sets;
std::uint64_t resource_use_sequence{};
constexpr std::size_t resource_cache_capacity = 8U;

std::mutex features_mutex;
std::deque<FeatureState> feature_states;



template <typename T>
void release(T*& object) noexcept {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

// Unity's floating-point color targets can use typeless RGBA32 storage.
// Preserve default view inference for every other resource format.
HRESULT create_color_srv(ID3D11Device* device, ID3D11Resource* resource,
    ID3D11ShaderResourceView** view) noexcept {
    D3D11_TEXTURE2D_DESC texture_desc{};
    ID3D11Texture2D* texture{};
    if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) {
        texture->GetDesc(&texture_desc);
        release(texture);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipLevels = texture_desc.MipLevels;
    return device->CreateShaderResourceView(resource,
        texture_desc.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS ? &desc : nullptr, view);
}

HRESULT create_color_uav(ID3D11Device* device, ID3D11Resource* resource,
    DXGI_FORMAT format, ID3D11UnorderedAccessView** view) noexcept {
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    return device->CreateUnorderedAccessView(resource,
        format == DXGI_FORMAT_R32G32B32A32_TYPELESS ? &desc : nullptr, view);
}

[[nodiscard]] std::uint32_t read_ui(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    return get_ui(parameters, name);
}

[[nodiscard]] int read_i(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    int value{};
    return parameters != nullptr &&
        ngx_succeeded(parameters->Get(name, &value))
        ? value
        : 0;
}

[[nodiscard]] std::uint32_t read_integer_bits(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    int signed_value{};
    if (parameters != nullptr &&
        ngx_succeeded(parameters->Get(name, &signed_value))) {
        return static_cast<std::uint32_t>(signed_value);
    }
    return read_ui(parameters, name);
}

void release_resource_set(ResourceSet& resources) noexcept {
    release(resources.constant_buffer);
    release(resources.composite_shader);
    release(resources.dlss_srv);
    release(resources.dlss_output);
    release(resources.context);
}

[[nodiscard]] bool same_texture_desc(
    const D3D11_TEXTURE2D_DESC& left,
    const D3D11_TEXTURE2D_DESC& right
) noexcept {
    return left.Width == right.Width &&
        left.Height == right.Height &&
        left.MipLevels == right.MipLevels &&
        left.ArraySize == right.ArraySize &&
        left.Format == right.Format &&
        left.SampleDesc.Count == right.SampleDesc.Count &&
        left.SampleDesc.Quality == right.SampleDesc.Quality;
}

[[nodiscard]] bool initialize_resource_set(
    ID3D11DeviceContext* const context,
    const D3D11_TEXTURE2D_DESC& game_output_desc,
    const std::uint32_t private_width,
    const std::uint32_t private_height,
    ResourceSet& resources
) noexcept {
    if (context == nullptr || private_width == 0U || private_height == 0U) {
        return false;
    }

    ID3D11Device* device{};
    ID3D11Texture2D* dlss_output{};
    ID3D11ShaderResourceView* dlss_srv{};
    ID3D11ComputeShader* composite_shader{};
    ID3D11Buffer* constant_buffer{};

    const auto clean_up = [&]() noexcept {
        release(constant_buffer);
        release(composite_shader);
        release(dlss_srv);
        release(dlss_output);
        release(device);
    };

    context->GetDevice(&device);
    if (device == nullptr) {
        return false;
    }

    // IMPORTANT: unlike the old implementation, the private texture is the
    // size of the foveated output itself. DLSS writes the crop packed at (0, 0).
    D3D11_TEXTURE2D_DESC private_desc = game_output_desc;
    if (private_desc.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS)
        private_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    private_desc.Width = private_width;
    private_desc.Height = private_height;
    private_desc.Usage = D3D11_USAGE_DEFAULT;
    private_desc.BindFlags =
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    private_desc.CPUAccessFlags = 0U;
    private_desc.MiscFlags = 0U;

    auto result = device->CreateTexture2D(
        &private_desc,
        nullptr,
        &dlss_output
    );
    if (FAILED(result)) {
        clean_up();
        return false;
    }

    result = device->CreateShaderResourceView(
        dlss_output,
        nullptr,
        &dlss_srv
    );
    if (FAILED(result)) {
        clean_up();
        return false;
    }

    result = device->CreateComputeShader(
        d3d_shaders::composite11.data,
        d3d_shaders::composite11.size,
        nullptr,
        &composite_shader
    );
    if (FAILED(result)) {
        clean_up();
        return false;
    }

    D3D11_BUFFER_DESC buffer_desc{};
    buffer_desc.ByteWidth = constant_buffer_size;
    buffer_desc.Usage = D3D11_USAGE_DYNAMIC;
    buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    result = device->CreateBuffer(&buffer_desc, nullptr, &constant_buffer);
    if (FAILED(result)) {
        clean_up();
        return false;
    }

    resources.context = context;
    resources.context->AddRef();
    resources.dlss_output = dlss_output;
    resources.dlss_srv = dlss_srv;
    resources.composite_shader = composite_shader;
    resources.constant_buffer = constant_buffer;
    resources.game_output_desc = game_output_desc;
    resources.private_width = private_width;
    resources.private_height = private_height;

    dlss_output = nullptr;
    dlss_srv = nullptr;
    composite_shader = nullptr;
    constant_buffer = nullptr;
    clean_up();
    return true;
}

[[nodiscard]] ResourceSet* find_or_create_resources(
    ID3D11DeviceContext* const context,
    const D3D11_TEXTURE2D_DESC& game_output_desc,
    const std::uint32_t private_width,
    const std::uint32_t private_height
) noexcept {
    std::lock_guard lock(resources_mutex);
    for (auto& resources : resource_sets) {
        if (resources.context == context &&
            resources.private_width == private_width &&
            resources.private_height == private_height &&
            same_texture_desc(resources.game_output_desc, game_output_desc)) {
            resources.last_used = ++resource_use_sequence;
            return &resources;
        }
    }

    ResourceSet resources{};
    if (!initialize_resource_set(
            context,
            game_output_desc,
            private_width,
            private_height,
            resources
        )) {
        return nullptr;
    }

    resources.last_used = ++resource_use_sequence;
    resource_sets.push_back(resources);
    if (resource_sets.size() > resource_cache_capacity) {
        const auto oldest = std::min_element(
            resource_sets.begin(),
            resource_sets.end(),
            [](const ResourceSet& left, const ResourceSet& right) noexcept {
                return left.last_used < right.last_used;
            }
        );
        if (oldest != resource_sets.end() && &*oldest != &resource_sets.back()) {
            release_resource_set(*oldest);
            resource_sets.erase(oldest);
        }
    }
    return &resource_sets.back();
}

[[nodiscard]] ID3D11Resource* get_resource(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    ID3D11Resource* resource{};
    return parameters != nullptr &&
        ngx_succeeded(parameters->Get(name, &resource))
        ? resource
        : nullptr;
}

[[nodiscard]] bool in_bounds(
    const std::uint32_t base,
    const std::uint32_t size,
    const std::uint32_t capacity
) noexcept {
    return base <= capacity && size <= capacity - base;
}

[[nodiscard]] bool same_crop(
    const CropGeometry& left,
    const CropGeometry& right
) noexcept {
    return std::memcmp(&left, &right, sizeof(CropGeometry)) == 0;
}

[[nodiscard]] bool same_private_key(
    const PrivateFeatureKey& left,
    const PrivateFeatureKey& right
) noexcept {
    return left.feature == right.feature &&
        left.render_width == right.render_width &&
        left.render_height == right.render_height &&
        left.output_width == right.output_width &&
        left.output_height == right.output_height &&
        left.perf_quality == right.perf_quality &&
        left.create_flags == right.create_flags &&
        left.presets == right.presets && left.packed_motion == right.packed_motion;
}

[[nodiscard]] PrivateFeatureKey make_private_key(
    const std::uint32_t feature,
    const NgxParameters* const parameters,
    const CropGeometry& crop
) noexcept {
    PrivateFeatureKey key{};
    key.feature = feature;
    key.render_width = crop.input_width;
    key.render_height = crop.input_height;
    key.output_width = crop.output_width;
    key.output_height = crop.output_height;
    key.perf_quality = read_integer_bits(parameters, "PerfQualityValue");
    key.create_flags = read_integer_bits(parameters, "DLSS.Feature.Create.Flags");

    constexpr std::array<const char*, 6U> preset_names{
        "DLSS.Hint.Render.Preset.DLAA",
        "DLSS.Hint.Render.Preset.Quality",
        "DLSS.Hint.Render.Preset.Balanced",
        "DLSS.Hint.Render.Preset.Performance",
        "DLSS.Hint.Render.Preset.UltraPerformance",
        "DLSS.Hint.Render.Preset.UltraQuality",
    };
    for (std::size_t index{}; index < preset_names.size(); ++index) {
        key.presets[index] = read_integer_bits(parameters, preset_names[index]);
    }
    return key;
}

struct CreateParameterState {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t out_width{};
    std::uint32_t out_height{};
    std::uint32_t render_subrect_width{};
    std::uint32_t render_subrect_height{};
    std::uint32_t output_base_x{};
    std::uint32_t output_base_y{};
    int output_subrects{};
};

[[nodiscard]] CreateParameterState capture_create_parameters(
    const NgxParameters* const parameters
) noexcept {
    return {
        read_ui(parameters, "Width"),
        read_ui(parameters, "Height"),
        read_ui(parameters, "OutWidth"),
        read_ui(parameters, "OutHeight"),
        read_ui(parameters, "DLSS.Render.Subrect.Dimensions.Width"),
        read_ui(parameters, "DLSS.Render.Subrect.Dimensions.Height"),
        read_ui(parameters, "DLSS.Output.Subrect.Base.X"),
        read_ui(parameters, "DLSS.Output.Subrect.Base.Y"),
        read_i(parameters, "DLSS.Enable.Output.Subrects"),
    };
}

void restore_create_parameters(
    NgxParameters* const parameters,
    const CreateParameterState& state
) noexcept {
    parameters->Set("Width", state.width);
    parameters->Set("Height", state.height);
    parameters->Set("OutWidth", state.out_width);
    parameters->Set("OutHeight", state.out_height);
    parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Width",
        state.render_subrect_width
    );
    parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Height",
        state.render_subrect_height
    );
    parameters->Set("DLSS.Output.Subrect.Base.X", state.output_base_x);
    parameters->Set("DLSS.Output.Subrect.Base.Y", state.output_base_y);
    parameters->Set("DLSS.Enable.Output.Subrects", state.output_subrects);
}

[[nodiscard]] FeatureState* find_feature_state_locked(
    const NgxHandle* const game_handle
) noexcept {
    for (auto& state : feature_states) {
        if (state.game_handle == game_handle) {
            return &state;
        }
    }
    return nullptr;
}

[[nodiscard]] bool ensure_private_feature(
    ID3D11DeviceContext* const context,
    const NgxHandle* const game_handle,
    const NgxParameters* const parameters,
    const CropGeometry& crop,
    const PrivateFeatureKey& key,
    const bool preserve_history_on_move,
    ID3D11Resource* const packed_motion,
    NgxHandle*& private_handle,
    bool& force_reset
) noexcept {
    private_handle = nullptr;
    force_reset = false;
    if (context == nullptr || game_handle == nullptr || parameters == nullptr) {
        return false;
    }

    D3D11CreateFeatureFn create_feature{};
    D3D11ReleaseFeatureFn release_feature{};
    NgxHandle* old_private_handle{};
    bool key_changed{};
    bool crop_changed{};

    {
        std::lock_guard lock(features_mutex);
        auto* const state = find_feature_state_locked(game_handle);
        if (state == nullptr || state->create_feature == nullptr ||
            state->release_feature == nullptr) {
            return false;
        }

        create_feature = state->create_feature;
        release_feature = state->release_feature;
        key_changed = !state->has_private_key ||
            !same_private_key(state->private_key, key);
        crop_changed = !state->has_last_crop ||
            !same_crop(state->last_crop, crop);

        if (!key_changed) {
            state->last_crop = crop;
            state->has_last_crop = true;
            private_handle = state->private_handle;
            force_reset = crop_changed && !preserve_history_on_move;
            return private_handle != nullptr;
        }

        // Detach the old private handle while holding the state lock, but never
        // call NGX while holding it. Public NGX can enter the hooked core NGX
        // exports internally; holding features_mutex across that call would
        // deadlock when the nested hook tries to register/unregister a handle.
        old_private_handle = state->private_handle;
        state->private_handle = nullptr;
        state->has_private_key = false;
        state->last_crop = crop;
        state->has_last_crop = true;
    }

    if (old_private_handle != nullptr) {
        static_cast<void>(release_feature(old_private_handle));
    }

    auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
    const auto saved = capture_create_parameters(parameters);

    // Create a *separate* DLSS instance whose creation-time target exactly
    // matches the foveated crop. Output subrects do not resize an existing
    // feature: their output dimensions come from feature creation.
    mutable_parameters->Set("Width", crop.input_width);
    mutable_parameters->Set("Height", crop.input_height);
    mutable_parameters->Set("OutWidth", crop.output_width);
    mutable_parameters->Set("OutHeight", crop.output_height);
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Width",
        crop.input_width
    );
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Height",
        crop.input_height
    );
    mutable_parameters->Set("DLSS.Output.Subrect.Base.X", 0U);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.Y", 0U);
    mutable_parameters->Set("DLSS.Enable.Output.Subrects", 0);

    ID3D11Resource* original_motion{};
    std::uint32_t motion_x{}, motion_y{};
    if (packed_motion) {
        original_motion = get_resource(parameters, "MotionVectors");
        motion_x = read_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
        motion_y = read_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y");
        mutable_parameters->Set("MotionVectors", packed_motion);
        mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.X", 0U);
        mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.Y", 0U);
    }
    NgxHandle* created{};
    const auto result = create_feature(
        context,
        key.feature,
        mutable_parameters,
        &created
    );

    if (packed_motion) {
        mutable_parameters->Set("MotionVectors", original_motion);
        mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.X", motion_x);
        mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.Y", motion_y);
    }
    restore_create_parameters(mutable_parameters, saved);

    if (!ngx_succeeded(result) || created == nullptr) {
        return false;
    }

    bool keep_created{};
    {
        std::lock_guard lock(features_mutex);
        auto* const state = find_feature_state_locked(game_handle);
        if (state != nullptr) {
            state->private_handle = created;
            state->private_key = key;
            state->has_private_key = true;
            private_handle = created;
            keep_created = true;
        }
    }

    if (!keep_created) {
        static_cast<void>(release_feature(created));
        return false;
    }

    force_reset = true;
    return true;
}

}  // namespace

struct D3D11Evaluation {
    const NgxHandle* game_handle{};
    ID3D11Resource* original_motion{};
    std::shared_ptr<CropMotion11> corrected_motion;
    const NgxHandle* private_handle{};
    ID3D11Resource* original_output{};
    ID3D11Texture2D* private_output{};
    ID3D11ShaderResourceView* color_srv{};
    ID3D11ShaderResourceView* dlss_srv{};
    ID3D11ShaderResourceView* peripheral_base_srv{};
    std::uint32_t peripheral_base_width{};
    std::uint32_t peripheral_base_height{};
    ID3D11UnorderedAccessView* output_uav{};
    ID3D11ComputeShader* composite_shader{};
    ID3D11Buffer* constant_buffer{};

    std::uint32_t original_width{};
    std::uint32_t original_height{};
    std::uint32_t original_out_width{};
    std::uint32_t original_out_height{};
    std::uint32_t original_render_width{};
    std::uint32_t original_render_height{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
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
    int output_subrects{};
    int reset{};
    CropGeometry crop{};
    Settings settings{};
};

namespace {

void destroy_evaluation(D3D11Evaluation* const evaluation) noexcept {
    if (evaluation == nullptr) {
        return;
    }
    release(evaluation->original_motion);
    release(evaluation->constant_buffer);
    release(evaluation->composite_shader);
    release(evaluation->output_uav);
    release(evaluation->dlss_srv);
    release(evaluation->peripheral_base_srv);
    release(evaluation->color_srv);
    release(evaluation->private_output);
    release(evaluation->original_output);
    delete evaluation;
}

}  // namespace

extern "C" void register_d3d11_game_feature(
    const NgxHandle* const game_handle,
    const std::uint32_t feature,
    D3D11CreateFeatureFn const create_feature,
    D3D11ReleaseFeatureFn const release_feature,
    const NgxOutputExtent output,
    const bool preserve_existing
) noexcept {
    if (game_handle == nullptr || create_feature == nullptr) {
        return;
    }

    const bool output_valid = output.width != 0U && output.height != 0U;
    std::lock_guard lock(features_mutex);
    if (auto* const existing = find_feature_state_locked(game_handle);
        existing != nullptr) {
        if (preserve_existing) {
            if (existing->output.width == 0U && output_valid) {
                existing->output = output;
            }
            return;
        }
        existing->feature = feature;
        existing->create_feature = create_feature;
        if (release_feature != nullptr) {
            existing->release_feature = release_feature;
        }
        if (output_valid) existing->output = output;
        return;
    }

    FeatureState state{};
    state.game_handle = game_handle;
    state.feature = feature;
    state.create_feature = create_feature;
    state.release_feature = release_feature;
    if (output_valid) state.output = output;
    feature_states.push_back(state);
}

NgxOutputExtent d3d11_game_output_extent(
    const NgxHandle* const game_handle
) noexcept {
    std::lock_guard lock(features_mutex);
    const auto* const state = find_feature_state_locked(game_handle);
    return state == nullptr ? NgxOutputExtent{} : state->output;
}

// Preserve the callback pair captured during CreateFeature. Late adoption may
// only fill an absent game entry, never rewrite an existing or private feature.
extern "C" bool adopt_d3d11_game_feature(
    const NgxHandle* game_handle, const NgxParameters* parameters,
    D3D11CreateFeatureFn create_feature, D3D11ReleaseFeatureFn release_feature
) noexcept {
    if (!game_handle || !parameters) return false;
    std::lock_guard lock(features_mutex);
    for (const auto& entry : feature_states) {
        if (entry.private_handle == game_handle) return false;
    }
    if (!create_feature || !release_feature ||
        !get_ui(parameters, "Width") || !get_ui(parameters, "Height") ||
        !get_ui(parameters, "OutWidth") || !get_ui(parameters, "OutHeight")) return false;
    std::uint32_t flags{}, quality{};
    if (!try_get_ngx_integer_bits(parameters, "DLSS.Feature.Create.Flags", flags) ||
        !try_get_ngx_integer_bits(parameters, "PerfQualityValue", quality)) return false;
    for (const auto* name : {"Color", "Depth", "MotionVectors", "Output"}) {
        if (!get_resource(parameters, name)) return false;
    }
    if (find_feature_state_locked(game_handle)) return true;
    FeatureState state{};
    state.game_handle = game_handle; state.feature = 1U;
    state.create_feature = create_feature; state.release_feature = release_feature;
    feature_states.push_back(state);
    trace_event("Adopted existing DX11 DLSS feature on evaluation handle=%p", game_handle);
    return true;
}

extern "C" void unregister_d3d11_game_feature(
    const NgxHandle* const game_handle
) noexcept {
    if (game_handle == nullptr) {
        return;
    }

    NgxHandle* private_handle{};
    D3D11ReleaseFeatureFn release_feature{};
    {
        std::lock_guard lock(features_mutex);
        for (auto iterator = feature_states.begin();
             iterator != feature_states.end(); ++iterator) {
            if (iterator->game_handle != game_handle) {
                continue;
            }

            private_handle = iterator->private_handle;
            release_feature = iterator->release_feature;
            feature_states.erase(iterator);
            break;
        }
    }

    // Same rule as private creation: do not call NGX while holding the state
    // mutex because a public release can enter our core release hook.
    if (private_handle != nullptr && release_feature != nullptr) {
        static_cast<void>(release_feature(private_handle));
    }
}

extern "C" D3D11Evaluation* prepare_d3d11_private(
    ID3D11DeviceContext* const context,
    const NgxHandle* const game_handle,
    const NgxParameters* const parameters,
    const Settings& settings
) noexcept {
    if (!settings.enabled) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::disabled
        );
        return nullptr;
    }
    if (context == nullptr || game_handle == nullptr || parameters == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::invalid_arguments
        );
        return nullptr;
    }
    auto* const color_resource = get_resource(parameters, "Color");
    auto* const output_resource = get_resource(parameters, "Output");
    if (color_resource == nullptr || output_resource == nullptr ||
        color_resource == output_resource) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::missing_resources
        );
        return nullptr;
    }

    ID3D11Texture2D* color{};
    ID3D11Texture2D* output{};
    if (FAILED(color_resource->QueryInterface(IID_PPV_ARGS(&color))) ||
        FAILED(output_resource->QueryInterface(IID_PPV_ARGS(&output)))) {
        release(color);
        release(output);
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::unsupported_resources
        );
        return nullptr;
    }

    D3D11_TEXTURE2D_DESC color_desc{};
    D3D11_TEXTURE2D_DESC output_desc{};
    color->GetDesc(&color_desc);
    output->GetDesc(&output_desc);
    release(color);
    release(output);

    const auto width = read_ui(parameters, "Width");
    const auto height = read_ui(parameters, "Height");
    const auto out_width = read_ui(parameters, "OutWidth");
    const auto out_height = read_ui(parameters, "OutHeight");
    const auto original_render_width = read_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Width"
    );
    const auto original_render_height = read_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Height"
    );
    const auto active_render_width = original_render_width == 0U
        ? width
        : original_render_width;
    const auto active_render_height = original_render_height == 0U
        ? height
        : original_render_height;

    const auto color_x = read_ui(
        parameters,
        "DLSS.Input.Color.Subrect.Base.X"
    );
    const auto color_y = read_ui(
        parameters,
        "DLSS.Input.Color.Subrect.Base.Y"
    );
    const auto output_x = read_ui(parameters, "DLSS.Output.Subrect.Base.X");
    const auto output_y = read_ui(parameters, "DLSS.Output.Subrect.Base.Y");

    const auto view_id = static_cast<DlssViewId>(
        reinterpret_cast<std::uintptr_t>(game_handle)
    );
    auto effective_settings = settings_for_view(settings, view_id);
    CropGeometry crop{};
    bool gaze_reset{};
    const ScopedEyeIdentityInputs eye_identity_scope(view_id,
        eye_identity_subrects(parameters, active_render_width, active_render_height, out_width, out_height),
        eye_identity_ngx_projection(parameters));
    if (width == 0U || height == 0U || out_width == 0U || out_height == 0U ||
        active_render_width == 0U || active_render_height == 0U ||
        output_desc.MipLevels != 1U || output_desc.ArraySize != 1U ||
        output_desc.SampleDesc.Count != 1U ||
        (output_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0U ||
        (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0U ||
        !in_bounds(color_x, active_render_width, color_desc.Width) ||
        !in_bounds(color_y, active_render_height, color_desc.Height) ||
        !in_bounds(output_x, out_width, output_desc.Width) ||
        !in_bounds(output_y, out_height, output_desc.Height) ||
        !calculate_coordinated_crop(
            settings,
            view_id,
            output_resource,
            active_render_width,
            active_render_height,
            out_width,
            out_height,
            output_x,
            output_y,
            crop,
            gaze_reset
        )) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::incompatible_contract
        );
        return nullptr;
    }
    if (uses_coordinated_center(settings)) {
        const auto offsets = foveation_offsets_from_geometry(
            crop, active_render_width, active_render_height
        );
        effective_settings.x_offset = offsets.x;
        effective_settings.height_offset = offsets.y;
        apply_gaze_previews(effective_settings, view_id);
    }
    // Cheeky's SR observed this evaluation's eye identity (the crop solver).
    eye_identity_evaluation_sampled = true;
    if (eye_identity_gpu_enabled()) {
        // Eye identity depth sample, inside the foveated crop when it fits (see
        // the D3D12 sample); the game's depth is complete here.
        auto depth_x = read_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
        auto depth_y = read_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y");
        auto depth_width = active_render_width, depth_height = active_render_height;
        if (crop.input_width >= 64U && crop.input_height >= 64U &&
            crop.input_base_x + crop.input_width <= active_render_width &&
            crop.input_base_y + crop.input_height <= active_render_height) {
            depth_x += crop.input_base_x;
            depth_y += crop.input_base_y;
            depth_width = crop.input_width;
            depth_height = crop.input_height;
        }
        eye_identity_gpu11_evaluation(context, view_id, get_resource(parameters, "Depth"), depth_x, depth_y,
            depth_width, depth_height, (read_integer_bits(parameters, "DLSS.Feature.Create.Flags") & (1U << 3U)) != 0U);
    }

    // DLSS supports output sizes down to 32x32. Do not attempt to create a
    // private feature below that contract; fall back to the game's own DLSS.
    if (crop.output_width < 32U || crop.output_height < 32U) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::incompatible_contract
        );
        return nullptr;
    }
    note_stereo_view_geometry(
        static_cast<DlssViewId>(reinterpret_cast<std::uintptr_t>(game_handle)),
        active_render_width,
        active_render_height,
        out_width,
        out_height,
        crop
    );

    const auto reconstruction = supersampled_crop(crop, settings.center_supersampling);

    auto* const resources = find_or_create_resources(
        context,
        output_desc,
        reconstruction.output_width,
        reconstruction.output_height
    );
    if (resources == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::resource_initialization_failed
        );
        return nullptr;
    }

    auto* const evaluation = new (std::nothrow) D3D11Evaluation{};
    if (evaluation == nullptr) {
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::allocation_failed
        );
        return nullptr;
    }

    ID3D11Device* device{};
    context->GetDevice(&device);
    if (device == nullptr || FAILED(create_color_srv(
            device,
            color_resource,
            &evaluation->color_srv
        )) || FAILED(create_color_uav(
            device,
            output_resource,
            output_desc.Format,
            &evaluation->output_uav
        ))) {
        release(device);
        destroy_evaluation(evaluation);
        diagnostic_note_state(
            DiagnosticApi::d3d11,
            DiagnosticState::resource_initialization_failed
        );
        return nullptr;
    }
    release(device);

    evaluation->game_handle = game_handle;
    evaluation->original_output = output_resource;
    evaluation->original_output->AddRef();
    evaluation->private_output = resources->dlss_output;
    evaluation->private_output->AddRef();
    evaluation->dlss_srv = resources->dlss_srv;
    evaluation->dlss_srv->AddRef();
    evaluation->composite_shader = resources->composite_shader;
    evaluation->composite_shader->AddRef();
    evaluation->constant_buffer = resources->constant_buffer;
    evaluation->constant_buffer->AddRef();

    evaluation->original_width = width;
    evaluation->original_height = height;
    evaluation->original_out_width = out_width;
    evaluation->original_out_height = out_height;
    evaluation->original_render_width = original_render_width;
    evaluation->original_render_height = original_render_height;
    evaluation->render_width = active_render_width;
    evaluation->render_height = active_render_height;
    evaluation->output_width = out_width;
    evaluation->output_height = out_height;
    evaluation->color_x = color_x;
    evaluation->color_y = color_y;
    evaluation->depth_x = read_ui(
        parameters,
        "DLSS.Input.Depth.Subrect.Base.X"
    );
    evaluation->depth_y = read_ui(
        parameters,
        "DLSS.Input.Depth.Subrect.Base.Y"
    );
    evaluation->motion_x = read_ui(
        parameters,
        "DLSS.Input.MV.Subrect.Base.X"
    );
    evaluation->motion_y = read_ui(
        parameters,
        "DLSS.Input.MV.Subrect.Base.Y"
    );
    evaluation->output_x = output_x;
    evaluation->output_y = output_y;
    evaluation->output_subrects = read_i(
        parameters,
        "DLSS.Enable.Output.Subrects"
    );
    evaluation->reset = read_i(parameters, "Reset");
    evaluation->crop = crop;
    evaluation->settings = effective_settings;

    PrivateFeatureKey key{}, history_key{};
    CropGeometry previous{};
    bool has_history{};
    {
        std::lock_guard lock(features_mutex);
        if (const auto* state = find_feature_state_locked(game_handle)) {
            key = make_private_key(state->feature, parameters, reconstruction);
            history_key = state->private_key;
            previous = state->history_crop;
            has_history = state->has_private_key && state->has_history_crop;
        }
    }
    const bool motion_vectors_low_res = (key.create_flags & dlss_feature_flag_mv_low_res) != 0U;
    key.packed_motion = effective_settings.fix_motion_blur && key.feature == 1U && motion_vectors_low_res;
    const auto motion_crop_x = motion_vectors_low_res ? crop.input_base_x : crop.output_base_x - output_x;
    const auto motion_crop_y = motion_vectors_low_res ? crop.input_base_y : crop.output_base_y - output_y;
    const auto motion_x = std::uint64_t{evaluation->motion_x} + motion_crop_x;
    const auto motion_y = std::uint64_t{evaluation->motion_y} + motion_crop_y;
    const bool resize_motion = !motion_vectors_low_res &&
        (reconstruction.output_width != crop.output_width || reconstruction.output_height != crop.output_height);
    const bool preserve_history_on_move = uses_coordinated_center(settings);
    const bool moved = preserve_history_on_move && has_history && !same_crop(previous, crop);
    CropMotionOffset offset{};
    bool correct_motion{};
    if (moved && !gaze_reset && evaluation->reset == 0 && same_private_key(history_key, key)) {
        float scale_x = 1.0F, scale_y = 1.0F;
        parameters->Get("MV.Scale.X", &scale_x);
        parameters->Get("MV.Scale.Y", &scale_y);
        correct_motion = crop_motion_offset(previous, crop, motion_vectors_low_res, scale_x, scale_y, offset);
        if (!correct_motion) offset = {};
    }
    if ((key.packed_motion || resize_motion || correct_motion) && motion_x <= UINT32_MAX && motion_y <= UINT32_MAX) {
        auto* const motion = get_resource(parameters, "MotionVectors");
        evaluation->corrected_motion = create_crop_motion11(context, motion,
            static_cast<std::uint32_t>(motion_x), static_cast<std::uint32_t>(motion_y),
            motion_vectors_low_res ? crop.input_width : crop.output_width,
            motion_vectors_low_res ? crop.input_height : crop.output_height, offset,
            motion_vectors_low_res ? crop.input_width : reconstruction.output_width,
            motion_vectors_low_res ? crop.input_height : reconstruction.output_height);
        if (evaluation->corrected_motion) {
            evaluation->original_motion = motion;
            motion->AddRef();
        }
    }
    auto* const prepared_motion = crop_motion_resource(evaluation->corrected_motion);
    if (resize_motion && !prepared_motion) {
        // A history reset cannot repair an incorrectly sized vector field.
        finish_d3d11(context, parameters, evaluation, 0xBAD00005U);
        return nullptr;
    }
    key.packed_motion = key.packed_motion && prepared_motion;
    NgxHandle* private_handle{};
    bool force_reset{};
    if (!ensure_private_feature(context, game_handle, parameters, reconstruction, key,
            preserve_history_on_move, key.packed_motion ? prepared_motion : nullptr, private_handle, force_reset)) {
        destroy_evaluation(evaluation);
        diagnostic_note_state(DiagnosticApi::d3d11, DiagnosticState::prepare_rejected);
        return nullptr;
    }
    evaluation->private_handle = private_handle;

    auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);

    // Color and depth use subrects of the game's textures. The private output
    // and any prepared motion texture start at (0, 0).
    mutable_parameters->Set(
        "Output",
        static_cast<ID3D11Resource*>(evaluation->private_output)
    );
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
        evaluation->color_x + crop.input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Color.Subrect.Base.Y",
        evaluation->color_y + crop.input_base_y
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.X",
        evaluation->depth_x + crop.input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.Y",
        evaluation->depth_y + crop.input_base_y
    );

    if (prepared_motion) mutable_parameters->Set("MotionVectors", prepared_motion);
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.X", prepared_motion ? 0U : static_cast<std::uint32_t>(motion_x));
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.Y", prepared_motion ? 0U : static_cast<std::uint32_t>(motion_y));
    mutable_parameters->Set("DLSS.Output.Subrect.Base.X", 0U);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.Y", 0U);
    mutable_parameters->Set("DLSS.Enable.Output.Subrects", 0);
    const bool motion_reset = preserve_history_on_move &&
        (!has_history || (moved && (!correct_motion || !prepared_motion)));
    if (force_reset || motion_reset || gaze_reset || evaluation->reset != 0) {
        mutable_parameters->Set("Reset", 1);
    }

    diagnostic_note_activation(DiagnosticApi::d3d11, crop);
    return evaluation;
}

extern "C" const NgxHandle* d3d11_private_handle(
    const D3D11Evaluation* const evaluation
) noexcept {
    return evaluation == nullptr ? nullptr : evaluation->private_handle;
}

void d3d11_set_composite_base(
    D3D11Evaluation* const evaluation,
    ID3D11ShaderResourceView* const base_srv,
    const std::uint32_t width,
    const std::uint32_t height
) noexcept {
    if (evaluation == nullptr || base_srv == nullptr ||
        width == 0U || height == 0U) {
        return;
    }
    release(evaluation->peripheral_base_srv);
    evaluation->peripheral_base_srv = base_srv;
    evaluation->peripheral_base_srv->AddRef();
    evaluation->peripheral_base_width = width;
    evaluation->peripheral_base_height = height;
}

extern "C" bool is_d3d11_private_handle(
    const NgxHandle* const handle
) noexcept {
    if (handle == nullptr) return false;
    std::lock_guard lock(features_mutex);
    for (const auto& state : feature_states) {
        if (state.private_handle == handle) return true;
    }
    return false;
}

void finish_d3d11(
    ID3D11DeviceContext* const context,
    const NgxParameters* const parameters,
    D3D11Evaluation* const evaluation,
    const NgxResult result
) noexcept {
    if (evaluation == nullptr) {
        return;
    }

    {
        std::lock_guard lock(features_mutex);
        if (auto* state = find_feature_state_locked(evaluation->game_handle)) {
            state->history_crop = evaluation->crop;
            state->has_history_crop = ngx_succeeded(result);
        }
    }

    if (parameters != nullptr) {
        auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
        if (evaluation->original_motion) mutable_parameters->Set("MotionVectors", evaluation->original_motion);
        mutable_parameters->Set("Output", evaluation->original_output);
        mutable_parameters->Set("Width", evaluation->original_width);
        mutable_parameters->Set("Height", evaluation->original_height);
        mutable_parameters->Set("OutWidth", evaluation->original_out_width);
        mutable_parameters->Set("OutHeight", evaluation->original_out_height);
        mutable_parameters->Set(
            "DLSS.Render.Subrect.Dimensions.Width",
            evaluation->original_render_width
        );
        mutable_parameters->Set(
            "DLSS.Render.Subrect.Dimensions.Height",
            evaluation->original_render_height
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
            evaluation->output_subrects
        );
        mutable_parameters->Set("Reset", evaluation->reset);
    }

    if (context == nullptr || !ngx_succeeded(result)) {
        destroy_evaluation(evaluation);
        return;
    }

    // Destination is the centered location in the game output. Source is the
    // packed private-DLSS texture starting at (0, 0).
    const bool has_peripheral_base =
        evaluation->peripheral_base_srv != nullptr &&
        evaluation->peripheral_base_width != 0U &&
        evaluation->peripheral_base_height != 0U;
    FoveatedConstants constants{
        {evaluation->output_width, evaluation->output_height},
        {evaluation->output_x, evaluation->output_y},
        {
            has_peripheral_base ? 0U : evaluation->color_x,
            has_peripheral_base ? 0U : evaluation->color_y,
        },
        {
            has_peripheral_base
                ? evaluation->peripheral_base_width
                : evaluation->render_width,
            has_peripheral_base
                ? evaluation->peripheral_base_height
                : evaluation->render_height,
        },
        {evaluation->crop.output_base_x, evaluation->crop.output_base_y},
        {evaluation->crop.output_width, evaluation->crop.output_height},
        evaluation->settings.width,
        evaluation->settings.height,
        evaluation->settings.x_offset,
        evaluation->settings.height_offset,
        evaluation->settings.roundness,
        evaluation->settings.transition_width,
        {0U, 0U},
        evaluation->settings.alignment_border_enabled ? 1U : 0U,
        evaluation->settings.next_jump_offset_x, evaluation->settings.next_jump_offset_y,
        evaluation->settings.next_jump_visible ? 1U : 0U,
    };

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(
            evaluation->constant_buffer,
            0U,
            D3D11_MAP_WRITE_DISCARD,
            0U,
            &mapped
        ))) {
        destroy_evaluation(evaluation);
        return;
    }
    std::memset(mapped.pData, 0, constant_buffer_size);
    std::memcpy(mapped.pData, &constants, sizeof(constants));
    context->Unmap(evaluation->constant_buffer, 0U);

    D3D11WriteBindingsScope write_bindings(context);
    ID3D11ComputeShader* previous_shader{};
    std::array<ID3D11ClassInstance*, 256U> previous_classes{};
    UINT previous_class_count = static_cast<UINT>(previous_classes.size());
    context->CSGetShader(
        &previous_shader,
        previous_classes.data(),
        &previous_class_count
    );

    ID3D11ShaderResourceView* previous_srvs[2]{};
    ID3D11UnorderedAccessView* previous_uav{};
    ID3D11Buffer* previous_constant_buffer{};
    context->CSGetShaderResources(0U, 2U, previous_srvs);
    context->CSGetUnorderedAccessViews(0U, 1U, &previous_uav);
    context->CSGetConstantBuffers(0U, 1U, &previous_constant_buffer);

    ID3D11ShaderResourceView* srvs[] = {
        has_peripheral_base
            ? evaluation->peripheral_base_srv
            : evaluation->color_srv,
        evaluation->dlss_srv,
    };
    context->CSSetShader(evaluation->composite_shader, nullptr, 0U);
    context->CSSetShaderResources(0U, 2U, srvs);
    context->CSSetUnorderedAccessViews(
        0U,
        1U,
        &evaluation->output_uav,
        nullptr
    );
    context->CSSetConstantBuffers(0U, 1U, &evaluation->constant_buffer);
    context->Dispatch(
        (evaluation->output_width + 15U) / 16U,
        (evaluation->output_height + 15U) / 16U,
        1U
    );

    ID3D11ShaderResourceView* null_srvs[2]{};
    ID3D11UnorderedAccessView* null_uav{};
    ID3D11Buffer* null_buffer{};
    context->CSSetShaderResources(0U, 2U, null_srvs);
    context->CSSetUnorderedAccessViews(0U, 1U, &null_uav, nullptr);
    context->CSSetConstantBuffers(0U, 1U, &null_buffer);
    context->CSSetShader(
        previous_shader,
        previous_classes.data(),
        previous_class_count
    );
    context->CSSetShaderResources(0U, 2U, previous_srvs);
    const UINT keep_uav_counter = static_cast<UINT>(-1);
    context->CSSetUnorderedAccessViews(
        0U,
        1U,
        &previous_uav,
        &keep_uav_counter
    );
    context->CSSetConstantBuffers(0U, 1U, &previous_constant_buffer);

    release(previous_constant_buffer);
    release(previous_uav);
    release(previous_srvs[1]);
    release(previous_srvs[0]);
    for (UINT index{}; index < previous_class_count; ++index) {
        release(previous_classes[index]);
    }
    release(previous_shader);
    destroy_evaluation(evaluation);
}

bool composite_d3d11_crop(
    ID3D11DeviceContext* const context,
    ID3D11Resource* const game_color,
    ID3D11Resource* const game_output,
    ID3D11Resource* const packed_dlss_output,
    const DlssFrameContract& contract,
    const CropGeometry& crop,
    const Settings& settings
) noexcept {
    if (context == nullptr || game_color == nullptr || game_output == nullptr ||
        packed_dlss_output == nullptr) return false;

    ID3D11Texture2D* output_texture{};
    if (FAILED(game_output->QueryInterface(IID_PPV_ARGS(&output_texture)))) {
        return false;
    }
    D3D11_TEXTURE2D_DESC output_desc{};
    output_texture->GetDesc(&output_desc);
    release(output_texture);

    auto* const resources = find_or_create_resources(
        context, output_desc, crop.output_width, crop.output_height
    );
    if (resources == nullptr) return false;

    ID3D11Device* device{};
    ID3D11ShaderResourceView* color_srv{};
    ID3D11ShaderResourceView* dlss_srv{};
    ID3D11UnorderedAccessView* output_uav{};
    context->GetDevice(&device);
    const bool views_ready = device != nullptr &&
        SUCCEEDED(create_color_srv(device, game_color, &color_srv)) &&
        SUCCEEDED(create_color_srv(device, packed_dlss_output, &dlss_srv)) &&
        SUCCEEDED(create_color_uav(device, game_output, output_desc.Format, &output_uav));
    release(device);
    if (!views_ready) {
        release(output_uav);
        release(dlss_srv);
        release(color_srv);
        return false;
    }

    const FoveatedConstants constants{
        {contract.output_width, contract.output_height},
        {contract.output_base_x, contract.output_base_y},
        {contract.color_base_x, contract.color_base_y},
        {contract.render_width, contract.render_height},
        {crop.output_base_x, crop.output_base_y},
        {crop.output_width, crop.output_height},
        settings.width, settings.height, settings.x_offset,
        settings.height_offset,
        settings.roundness, settings.transition_width,
        {0U, 0U},
        settings.alignment_border_enabled ? 1U : 0U,
        settings.next_jump_offset_x, settings.next_jump_offset_y,
        settings.next_jump_visible ? 1U : 0U,
        {settings.nr_border_x, settings.nr_border_y},
        {settings.nr_border_width, settings.nr_border_height},
        settings.nr_use_sr_foveation ? settings.roundness : settings.nr_roundness,
        settings.nr_border_width && settings.nr_alignment_border_enabled ? 1U : 0U,
        {},
    };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(resources->constant_buffer, 0U,
            D3D11_MAP_WRITE_DISCARD, 0U, &mapped))) {
        release(output_uav);
        release(dlss_srv);
        release(color_srv);
        return false;
    }
    std::memset(mapped.pData, 0, constant_buffer_size);
    std::memcpy(mapped.pData, &constants, sizeof(constants));
    context->Unmap(resources->constant_buffer, 0U);

    D3D11WriteBindingsScope write_bindings(context);
    ID3D11ComputeShader* previous_shader{};
    std::array<ID3D11ClassInstance*, 256U> previous_classes{};
    UINT previous_class_count = static_cast<UINT>(previous_classes.size());
    ID3D11ShaderResourceView* previous_srvs[2]{};
    ID3D11UnorderedAccessView* previous_uav{};
    ID3D11Buffer* previous_buffer{};
    context->CSGetShader(&previous_shader, previous_classes.data(), &previous_class_count);
    context->CSGetShaderResources(0U, 2U, previous_srvs);
    context->CSGetUnorderedAccessViews(0U, 1U, &previous_uav);
    context->CSGetConstantBuffers(0U, 1U, &previous_buffer);

    ID3D11ShaderResourceView* srvs[]{color_srv, dlss_srv};
    context->CSSetShader(resources->composite_shader, nullptr, 0U);
    context->CSSetShaderResources(0U, 2U, srvs);
    context->CSSetUnorderedAccessViews(0U, 1U, &output_uav, nullptr);
    context->CSSetConstantBuffers(0U, 1U, &resources->constant_buffer);
    context->Dispatch(
        (contract.output_width + 15U) / 16U,
        (contract.output_height + 15U) / 16U,
        1U
    );

    ID3D11ShaderResourceView* null_srvs[2]{};
    ID3D11UnorderedAccessView* null_uav{};
    ID3D11Buffer* null_buffer{};
    context->CSSetShaderResources(0U, 2U, null_srvs);
    context->CSSetUnorderedAccessViews(0U, 1U, &null_uav, nullptr);
    context->CSSetConstantBuffers(0U, 1U, &null_buffer);
    context->CSSetShader(previous_shader, previous_classes.data(), previous_class_count);
    context->CSSetShaderResources(0U, 2U, previous_srvs);
    const UINT keep_counter = static_cast<UINT>(-1);
    context->CSSetUnorderedAccessViews(0U, 1U, &previous_uav, &keep_counter);
    context->CSSetConstantBuffers(0U, 1U, &previous_buffer);

    release(previous_buffer);
    release(previous_uav);
    release(previous_srvs[1]);
    release(previous_srvs[0]);
    for (UINT index{}; index < previous_class_count; ++index) {
        release(previous_classes[index]);
    }
    release(previous_shader);
    release(output_uav);
    release(dlss_srv);
    release(color_srv);
    return true;
}

// Keep the old entry point as a safe fallback for any call site that has not
// been moved to the private-feature path yet. It deliberately does not attempt
// the invalid "smaller output via Output.Subrect.Base" contract.
D3D11Evaluation* prepare_d3d11(
    ID3D11DeviceContext* const,
    const NgxParameters* const,
    const Settings&
) noexcept {
    return nullptr;
}

void release_d3d11_resources() noexcept {
    release_crop_motion11();
    std::deque<FeatureState> states_to_release;
    {
        std::lock_guard lock(features_mutex);
        states_to_release.swap(feature_states);
    }

    for (auto& state : states_to_release) {
        if (state.private_handle != nullptr && state.release_feature != nullptr) {
            static_cast<void>(state.release_feature(state.private_handle));
            state.private_handle = nullptr;
        }
    }

    std::lock_guard lock(resources_mutex);
    for (auto& resources : resource_sets) {
        release_resource_set(resources);
    }
    resource_sets.clear();
    resource_use_sequence = 0U;
}


}  // namespace cheeky::foveated_dlss
