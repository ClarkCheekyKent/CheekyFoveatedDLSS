#pragma once

#include "gaze_projection.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace cheeky::foveated_dlss {
// Shadow eye identity: independent signals that say which DLSS view is the
// left eye. Phase 0 only compares them with the active assignment (markers or
// the evaluation-order fallback). Nothing here changes a mapping.
enum class EyeIdentitySignal : unsigned { camera_position, projection, count };
enum class EyeIdentityVerdict : unsigned { abstain, agree, disagree, unassigned };

inline const char* eye_identity_signal_name(EyeIdentitySignal signal) noexcept {
    switch (signal) {
    case EyeIdentitySignal::camera_position: return "camera_position";
    case EyeIdentitySignal::projection: return "projection";
    default: return "unknown";
    }
}

// Which of two views is left: 0 = first, 1 = second, -1 = abstain.
// The second camera sits to the right when its offset from the first runs
// along the first camera's right vector. A near-zero or mostly non-lateral
// offset (shared camera, AFR history, unrelated views) abstains.
inline int left_view_from_camera_positions(const GazeCameraPose& first, const GazeCameraPose& second) noexcept {
    if (!first.valid || !second.valid) return -1;
    const float d[3]{second.position[0] - first.position[0], second.position[1] - first.position[1],
        second.position[2] - first.position[2]};
    const float* r = first.right;
    const float right_length = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    const float separation = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!std::isfinite(right_length) || !std::isfinite(separation) || right_length < 1e-6F) return -1;
    // Engine units vary (metres, centimetres). Require a separation that is
    // not numerical noise relative to the camera's distance from the origin.
    const float origin = std::sqrt(first.position[0] * first.position[0] +
        first.position[1] * first.position[1] + first.position[2] * first.position[2]);
    if (separation <= 1e-5F * (1.F + origin)) return -1;
    const float along = (d[0] * r[0] + d[1] * r[1] + d[2] * r[2]) / right_length;
    if (std::abs(along) < 0.8F * separation) return -1;
    return along > 0.F ? 0 : 1;
}

// Eye (0 left, 1 right, -1 abstain) of one view from its projection's
// horizontal optical centre, against the two XR eyes' FOV optical centres.
// Symmetric headsets, or a projection between both, abstain.
inline int eye_from_projection_center(const GazeProjection& camera,
    const std::array<GazeProjection, 2>& xr) noexcept {
    float u{}, v{}, left_u{}, right_u{}, unused{};
    if (!projection_forward_center(camera, u, v) ||
        !projection_forward_center(xr[0], left_u, unused) ||
        !projection_forward_center(xr[1], right_u, unused)) return -1;
    if (std::abs(left_u - right_u) <= 0.01F) return -1;
    const float to_left = std::abs(u - left_u), to_right = std::abs(u - right_u);
    if (to_left + 0.005F < to_right) return 0;
    if (to_right + 0.005F < to_left) return 1;
    return -1;
}

struct EyeIdentitySignalCounts {
    std::uint64_t agree{}, disagree{}, abstain{}, unassigned{};
    std::uint64_t calibrated_agree{}, calibrated_disagree{};
    EyeIdentityVerdict last{};
};

struct EyeIdentityObservation {
    std::uint64_t view{};
    std::uintptr_t frame{};
    std::uint64_t now_ms{};
    GazeProjection projection{};
    GazeCameraPose pose{};
    int assigned_eye{-1}; // 0/1 from the current mapping, -1 unassigned
    bool calibrated{};
};

class EyeIdentityLedger {
public:
    // Latest submitted XR FOVs, used by the projection signal.
    void set_xr_projections(const std::array<GazeProjection, 2>& xr, std::uint64_t now_ms) noexcept {
        xr_ = xr; xr_ms_ = now_ms;
    }
    // Returns a signal whose verdict is a disagreement, for rate-limited logging.
    bool observe(const EyeIdentityObservation& o) noexcept {
        if (!o.view) return false;
        // Several passes (SR, NR) can observe one evaluation. Count it once.
        for (const auto& r : recent_)
            if (o.frame && r.view == o.view && r.frame == o.frame) return false;
        bool disagreement{};
        if (o.now_ms >= xr_ms_ && o.now_ms - xr_ms_ <= 1000) {
            const int eye = eye_from_projection_center(o.projection, xr_);
            disagreement |= count(EyeIdentitySignal::projection,
                eye < 0 ? EyeIdentityVerdict::abstain : judge(eye, o.assigned_eye), o.calibrated);
        }
        if (o.pose.valid && o.frame) {
            const Recent* other{};
            for (const auto& r : recent_)
                if (r.view && r.view != o.view && r.frame == o.frame && r.pose.valid &&
                    o.now_ms >= r.ms && o.now_ms - r.ms <= 100) other = &r;
            if (other) {
                const int left = left_view_from_camera_positions(other->pose, o.pose);
                EyeIdentityVerdict verdict = EyeIdentityVerdict::abstain;
                if (left >= 0) {
                    // left == 0: the earlier view is left, so this one is right.
                    const int this_eye = left == 0 ? 1 : 0;
                    const int other_eye = this_eye ^ 1;
                    if (o.assigned_eye < 0 || other->assigned_eye < 0 || o.assigned_eye == other->assigned_eye)
                        verdict = EyeIdentityVerdict::unassigned;
                    else verdict = o.assigned_eye == this_eye && other->assigned_eye == other_eye
                        ? EyeIdentityVerdict::agree : EyeIdentityVerdict::disagree;
                }
                disagreement |= count(EyeIdentitySignal::camera_position, verdict,
                    o.calibrated && other->calibrated);
            }
        }
        remember(o);
        return disagreement;
    }
    const EyeIdentitySignalCounts& counts(EyeIdentitySignal signal) const noexcept {
        return counts_[static_cast<unsigned>(signal)];
    }
    void reset() noexcept { *this = {}; }
    std::string summary(const char* separator = "\n") const {
        std::string out;
        char line[256]{};
        for (unsigned i = 0; i < static_cast<unsigned>(EyeIdentitySignal::count); ++i) {
            const auto& c = counts_[i];
            std::snprintf(line, sizeof(line),
                "%s agree=%llu disagree=%llu abstain=%llu unassigned=%llu calibrated_agree=%llu calibrated_disagree=%llu last=%s",
                eye_identity_signal_name(static_cast<EyeIdentitySignal>(i)),
                static_cast<unsigned long long>(c.agree), static_cast<unsigned long long>(c.disagree),
                static_cast<unsigned long long>(c.abstain), static_cast<unsigned long long>(c.unassigned),
                static_cast<unsigned long long>(c.calibrated_agree),
                static_cast<unsigned long long>(c.calibrated_disagree), verdict_name(c.last));
            if (!out.empty()) out += separator;
            out += line;
        }
        return out;
    }
    static const char* verdict_name(EyeIdentityVerdict v) noexcept {
        switch (v) {
        case EyeIdentityVerdict::agree: return "agree";
        case EyeIdentityVerdict::disagree: return "disagree";
        case EyeIdentityVerdict::unassigned: return "unassigned";
        default: return "abstain";
        }
    }

private:
    struct Recent {
        std::uint64_t view{}; std::uintptr_t frame{}; std::uint64_t ms{};
        GazeCameraPose pose{}; int assigned_eye{-1};
        bool calibrated{};
    };
    static EyeIdentityVerdict judge(int eye, int assigned) noexcept {
        if (assigned < 0) return EyeIdentityVerdict::unassigned;
        return eye == assigned ? EyeIdentityVerdict::agree : EyeIdentityVerdict::disagree;
    }
    bool count(EyeIdentitySignal signal, EyeIdentityVerdict verdict, bool calibrated) noexcept {
        auto& c = counts_[static_cast<unsigned>(signal)];
        c.last = verdict;
        switch (verdict) {
        case EyeIdentityVerdict::agree: ++c.agree; if (calibrated) ++c.calibrated_agree; break;
        case EyeIdentityVerdict::disagree: ++c.disagree; if (calibrated) ++c.calibrated_disagree; break;
        case EyeIdentityVerdict::unassigned: ++c.unassigned; break;
        default: ++c.abstain; break;
        }
        return verdict == EyeIdentityVerdict::disagree;
    }
    void remember(const EyeIdentityObservation& o) noexcept {
        Recent* slot = &recent_[0];
        for (auto& r : recent_) {
            if (r.view == o.view) { slot = &r; break; }
            if (r.ms < slot->ms) slot = &r;
        }
        *slot = {o.view, o.frame, o.now_ms, o.pose, o.assigned_eye, o.calibrated};
    }
    std::array<GazeProjection, 2> xr_{};
    std::uint64_t xr_ms_{};
    std::array<Recent, 8> recent_{};
    std::array<EyeIdentitySignalCounts, static_cast<unsigned>(EyeIdentitySignal::count)> counts_{};
};
} // namespace cheeky::foveated_dlss
