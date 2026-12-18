#pragma once

#include "frame_contract.hpp"
#include "settings.hpp"

#include <d3d11.h>
#include <d3d12.h>

#include <cstdint>

namespace cheeky::foveated_dlss {
// Shadow eye identity GPU signals: depth disparity, thumbnail match and the
// motion vector vote. On unless Settings::eye_identity_gpu is cleared. All work is
// low rate, bounded, recorded only when its private resources are idle and
// read back without ever waiting for the GPU. Results only feed the ledger.

// One D3D12 DLSS evaluation, after the final output has been written. Depth
// and motion vectors are NGX inputs (NON_PIXEL_SHADER_RESOURCE); the output is
// in output_state. Motion vectors are converted to output pixels by mv_scale.
struct EyeIdentityGpuEvaluation12 {
    ID3D12GraphicsCommandList* list{};
    DlssViewId view{};
    ID3D12Resource* depth{};
    std::uint32_t depth_x{}, depth_y{};
    std::uint32_t render_width{}, render_height{};
    bool depth_inverted{};
    ID3D12Resource* motion{};
    std::uint32_t mv_x{}, mv_y{}, mv_width{}, mv_height{};
    float mv_scale_x{}, mv_scale_y{};
    ID3D12Resource* output{};
    D3D12_RESOURCE_STATES output_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    std::uint32_t output_x{}, output_y{}, output_width{}, output_height{};
};
void eye_identity_gpu12_evaluation(const EyeIdentityGpuEvaluation12&) noexcept;
// A submitted eye image, captured on its own queue before the host releases it.
void eye_identity_gpu12_submission(ID3D12Resource* image, ID3D12CommandQueue* queue, D3D12_RESOURCE_STATES state,
    unsigned eye, unsigned slice, float u0, float v0, float u1, float v1) noexcept;
void eye_identity_gpu12_submitted(ID3D12CommandQueue*, ID3D12CommandList*) noexcept;
void eye_identity_gpu12_list_reset(ID3D12GraphicsCommandList*) noexcept;
// Signals fences for submitted work and reads completed results. Never waits.
void eye_identity_gpu12_collect() noexcept;
// True once an error or a removed device turned the D3D12 passes off.
bool eye_identity_gpu12_disabled() noexcept;
void eye_identity_gpu12_reset_for_tests() noexcept;

// D3D11: depth disparity only. Called on the evaluating context.
void eye_identity_gpu11_evaluation(ID3D11DeviceContext*, DlssViewId view, ID3D11Resource* depth,
    std::uint32_t depth_x, std::uint32_t depth_y, std::uint32_t width, std::uint32_t height, bool inverted) noexcept;

[[nodiscard]] inline bool eye_identity_gpu_enabled() noexcept { return eye_identity_gpu_requested(); }
} // namespace cheeky::foveated_dlss
