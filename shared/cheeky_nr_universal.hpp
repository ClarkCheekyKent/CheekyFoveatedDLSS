#pragma once
// ABI between the OpenXR layer and CheekyFoveatedDLSSRuntime.dll for
// Universal DLSS 5: the layer evaluates DLSS-NR on each submitted eye image
// through the runtime's NGX feature cache, codec and per-view history.
// Both exports are optional; an older runtime simply leaves Universal off.
#include <cstdint>
#include <cstddef>
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

constexpr std::uint32_t CHEEKY_NR_UNIVERSAL_ABI = 1;

// V1 accepts Uniform and Warp. V2 also accepts Residual. V3 allows combinations and a crop.
enum NrSpatialMode : unsigned { NrUniform = 0, NrWarp = 1, NrResidual = 2, NrWarpResidual = 3 };
struct NrLayoutOptions {
    unsigned packing{}, vertical{}, half_periphery{}, spatial{};
    float scale{1}, core{.2f}, curve{.5f}, feather{.08f}, motion_x{1}, motion_y{1};
    float warp_crop{}; // Fraction removed from each side of the original eye.
    float warp_distance{-1}; // -1 selects the legacy fixed-budget warp.
    float warp_feather{.25f};
    float warp_strength{1.f};
    bool operator==(const NrLayoutOptions&) const = default;
};
constexpr auto NR_LAYOUT_LEGACY_SIZE = offsetof(NrLayoutOptions, warp_crop);
constexpr auto NR_LAYOUT_V3_SIZE = offsetof(NrLayoutOptions, warp_distance);
constexpr auto NR_LAYOUT_V4_SIZE = offsetof(NrLayoutOptions, warp_strength);
constexpr float nr_warp_edge_density(float strength) {
    return 1.f - .75f * strength;
}
constexpr float nr_warp_band_density(float strength) {
    return (1.f + nr_warp_edge_density(strength)) * .5f;
}
constexpr float nr_warp_coverage(float focus, float distance) {
    return focus + (1.f - focus) * distance;
}
constexpr float nr_warp_working_extent(float focus, float coverage, float strength) {
    return focus + (coverage - focus) * nr_warp_band_density(strength);
}
using NrLayoutQuery = bool(__cdecl*)(NrLayoutOptions*);

// Read once per native stereo pair.
struct CheekyNrUniversalOptionsV1 {
    std::uint32_t abi{4}; // Options v4; eye/status ABI stays v1.
    std::uint32_t size{sizeof(CheekyNrUniversalOptionsV1)};
    std::uint32_t enabled{}; // DLSS-NR on, NR source Universal, processing allowed.
    std::uint32_t motion{}; // 0 optical flow, 1 game DLSS vectors (optical flow when unavailable), 2 none (zero vectors).
    std::uint32_t depth{}; // 0 automatic, 1 game DLSS depth, 2 none (flat depth).
    std::uint32_t share_optical{}; // Reuse FG's center optical flow when FG computes one.
    std::uint32_t optical_preset{}, optical_percent{}, optical_grid{}; // NR's own flow.
    std::uint32_t center_from_fg{}; // FG's region follows SR placement and gaze; reuse its center.
    // NR region, to size the optical-flow window: fraction of the eye and the
    // static per-eye center (eye UV) used when FG's center is not reused.
    std::uint32_t foveated{};
    float width{1}, height{1};
    float center_u[2]{.5f, .5f}, center_v[2]{.5f, .5f};
    std::uint32_t automatic_alignment{};
    float aligned_height_offset{};
    // v3: Eye tracking (real or simulated) is the center source. When NR does
    // not reuse FG's region, the layer centers it on the frame's projected gaze.
    std::uint32_t follow_gaze{};
    std::uint32_t reserved_optical{}; // Former packed optical-flow option. Must be zero.
};
constexpr std::uint32_t CHEEKY_NR_UNIVERSAL_OPTIONS_V1_SIZE = offsetof(CheekyNrUniversalOptionsV1, automatic_alignment);
constexpr std::uint32_t CHEEKY_NR_UNIVERSAL_OPTIONS_V2_SIZE = offsetof(CheekyNrUniversalOptionsV1, follow_gaze);

constexpr std::uint32_t CHEEKY_NR_UNIVERSAL_OPTIONS_V3_SIZE = offsetof(CheekyNrUniversalOptionsV1, reserved_optical);

// One eye. The runtime records guides, NR and codec passes on `list`; the
// caller executes it. `color` is the full eye image, UAV-capable, and is
// rewritten in place. Every texture must stay alive until `list` retires.
struct CheekyNrUniversalEyeV1 {
    std::uint32_t abi{CHEEKY_NR_UNIVERSAL_ABI};
    std::uint32_t size{sizeof(CheekyNrUniversalEyeV1)};
    ID3D12GraphicsCommandList* list{};
    std::uint32_t eye{}; // 0 left, 1 right; selects the independent NR history.
    std::uint32_t reset{}; // History discontinuity seen by the layer.
    ID3D12Resource* color{};
    std::uint32_t color_state{}; // D3D12_RESOURCE_STATES before and after the call.
    std::uint32_t width{}, height{}; // Eye image extent inside `color` (origin 0,0).
    std::uint32_t hdr{}; // Color is linear HDR (float format).
    // Stored vectors times uv_scale = current-to-previous displacement in eye UV.
    ID3D12Resource* motion{};
    std::uint32_t motion_state{};
    std::uint32_t motion_x{}, motion_y{}, motion_width{}, motion_height{}; // Texels covering the whole eye.
    float motion_uv_scale_x{1}, motion_uv_scale_y{1};
    std::uint32_t motion_jittered{};
    float jitter_uv_x{}, jitter_uv_y{};
    // Null selects the runtime's flat-depth fallback.
    ID3D12Resource* depth{};
    std::uint32_t depth_state{};
    std::uint32_t depth_x{}, depth_y{}, depth_width{}, depth_height{};
    std::uint32_t depth_inverted{};
    // NR region center in eye UV (FG's SR-matched center); otherwise static SR placement.
    std::uint32_t has_center{};
    float center_u{.5f}, center_v{.5f};
    // Reported in the menu only.
    std::uint32_t game_motion{}, shared_flow{};
    // Eye UV rectangle (x,y,w,h) the motion and depth texel rects cover. A
    // guide texture may hold only a box around the NR region.
    float motion_cover[4]{0, 0, 1, 1}, depth_cover[4]{0, 0, 1, 1};
};
// Layers built before the cover rectangles send the whole-eye prefix.
inline constexpr std::size_t CHEEKY_NR_UNIVERSAL_EYE_V1_SIZE = offsetof(CheekyNrUniversalEyeV1, motion_cover);

// Layer status for the menu, reported once per native stereo pair.
struct CheekyNrUniversalStatusV1 {
    std::uint32_t abi{CHEEKY_NR_UNIVERSAL_ABI};
    std::uint32_t size{sizeof(CheekyNrUniversalStatusV1)};
    std::uint32_t evaluated[2]{}; // NR output presented for this eye.
    std::uint32_t game_motion{}, game_depth{}, shared_flow{};
    std::uint32_t fallback{}; // This pair was presented without NR.
    std::uint32_t reset{}; // This pair reset NR history.
    float flow_ms{}, vectors_ms{}; // Last measured GPU time, both eyes; 0 when unmeasured.
    const char* reason{}; // Static string; why NR was skipped, else null.
};

using CheekyNrGetUniversalOptionsV1Fn = bool(__cdecl*)(CheekyNrUniversalOptionsV1*);
using CheekyNrEvaluateUniversalV1Fn = bool(__cdecl*)(const CheekyNrUniversalEyeV1*);
using CheekyNrReportUniversalV1Fn = void(__cdecl*)(const CheekyNrUniversalStatusV1*);

// Optional placement diagnostic, separate from the existing status ABI.
struct CheekyNrUniversalAlignmentV1 {
    std::uint32_t abi{1},size{sizeof(CheekyNrUniversalAlignmentV1)};
    std::uint32_t projection_alignment{}; // Both evaluated eye centers match direct XR alignment.
};
using CheekyNrReportUniversalAlignmentV1Fn = void(__cdecl*)(const CheekyNrUniversalAlignmentV1*);
