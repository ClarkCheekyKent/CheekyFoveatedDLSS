#pragma once

#include "frame_contract.hpp"
#include "ngx_abi.hpp"
#include "settings.hpp"

#include <d3d11.h>
#include <d3d12.h>

#include <atomic>
#include <cstdint>

namespace cheeky::foveated_dlss {
// Eye identity GPU signals: depth disparity, thumbnail match and the motion
// vector vote. On unless Settings::eye_identity_gpu is cleared. All work is
// low rate (back to back during a burst), bounded, recorded only when its
// private resources are idle and read back without ever waiting for the GPU.
// Results feed the ledger and its vote.

// Set when Cheeky's own SR pass sampled the evaluation in progress, so the
// sampler after the game's call (Cheeky's SR off) does not sample it again.
inline thread_local bool eye_identity_evaluation_sampled{};
class EyeIdentitySampleScope {
    bool previous_;
public:
    EyeIdentitySampleScope() noexcept : previous_(eye_identity_evaluation_sampled) { eye_identity_evaluation_sampled = false; }
    // A nested call (a public runtime forwarding to the hooked core runtime)
    // that sampled counts for the enclosing call too.
    ~EyeIdentitySampleScope() { eye_identity_evaluation_sampled = previous_ || eye_identity_evaluation_sampled; }
    bool sampled() const noexcept { return eye_identity_evaluation_sampled; }
    EyeIdentitySampleScope(const EyeIdentitySampleScope&) = delete;
    EyeIdentitySampleScope& operator=(const EyeIdentitySampleScope&) = delete;
};
// After a game DLSS evaluation that Cheeky's SR did not reconstruct, at the
// point FG takes its guides: keeps the eye roles and per-evaluation checks
// running, and samples the GPU signals with a depth window around each view's
// forward point instead of the foveated crop. Quad views are skipped.
void eye_identity_sample_d3d12_passthrough(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxResult result) noexcept;
// The NGX dispatcher reaches the D3D12 sampler through this pointer, set by
// the hooks module, so the dispatcher builds without it (tests).
using EyeIdentityPassthrough12 = void (*)(ID3D12GraphicsCommandList*, const NgxHandle*, const NgxParameters*,
    NgxResult) noexcept;
inline std::atomic<EyeIdentityPassthrough12> eye_identity_passthrough12{};
inline void eye_identity_after_ngx12(ID3D12GraphicsCommandList* list, const NgxHandle* handle,
    const NgxParameters* parameters, NgxResult result) noexcept {
    if (const auto sample = eye_identity_passthrough12.load(std::memory_order_acquire)) sample(list, handle, parameters, result);
}
void eye_identity_sample_d3d11_passthrough(ID3D11DeviceContext* context, const NgxHandle* handle,
    const NgxParameters* parameters) noexcept;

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
bool eye_identity_gpu12_prepare_for_tests(ID3D12Device*) noexcept;
void eye_identity_gpu12_reset_for_tests() noexcept;

// D3D11: depth disparity only. Called on the evaluating context.
void eye_identity_gpu11_evaluation(ID3D11DeviceContext*, DlssViewId view, ID3D11Resource* depth,
    std::uint32_t depth_x, std::uint32_t depth_y, std::uint32_t width, std::uint32_t height, bool inverted) noexcept;

[[nodiscard]] inline bool eye_identity_gpu_enabled() noexcept { return eye_identity_gpu_requested(); }
} // namespace cheeky::foveated_dlss
