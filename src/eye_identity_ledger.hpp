#pragma once

#include "gaze_projection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace cheeky::foveated_dlss {
// Eye identity: independent signals that say which DLSS view is the left eye.
// Each verdict is compared with the active assignment (markers or the
// evaluation-order roles). Without marker calibration, the combined vote below
// decides whether the evaluation-order roles are swapped.
enum class EyeIdentitySignal : unsigned {
    camera_position,
    projection,
    resource_identity,
    atlas_subrect,
    ngx_projection,
    host_declared,
    release_order,
    single_handle_alternation,
    depth_disparity,
    thumbnail_match,
    motion_vector_vote,
    count
};
enum class EyeIdentityVerdict : unsigned { abstain, agree, disagree, unassigned };
inline constexpr unsigned eye_identity_signal_count = static_cast<unsigned>(EyeIdentitySignal::count);

inline const char* eye_identity_signal_name(EyeIdentitySignal signal) noexcept {
    switch (signal) {
    case EyeIdentitySignal::camera_position: return "camera_position";
    case EyeIdentitySignal::projection: return "projection";
    case EyeIdentitySignal::resource_identity: return "resource_identity";
    case EyeIdentitySignal::atlas_subrect: return "atlas_subrect";
    case EyeIdentitySignal::ngx_projection: return "ngx_projection";
    case EyeIdentitySignal::host_declared: return "host_declared";
    case EyeIdentitySignal::release_order: return "release_order";
    case EyeIdentitySignal::single_handle_alternation: return "single_handle_alternation";
    case EyeIdentitySignal::depth_disparity: return "depth_disparity";
    case EyeIdentitySignal::thumbnail_match: return "thumbnail_match";
    case EyeIdentitySignal::motion_vector_vote: return "motion_vector_vote";
    default: return "unknown";
    }
}

// Verdict for one view: eye 0/1 implied by a signal, -1 when it abstains.
inline EyeIdentityVerdict eye_identity_view_verdict(int eye, int assigned) noexcept {
    if (eye < 0 || eye > 1) return EyeIdentityVerdict::abstain;
    if (assigned < 0 || assigned > 1) return EyeIdentityVerdict::unassigned;
    return eye == assigned ? EyeIdentityVerdict::agree : EyeIdentityVerdict::disagree;
}

// Verdict for two views when a signal says which is left: 0 = first,
// 1 = second, -1 = abstain. Both views need distinct assigned eyes.
inline EyeIdentityVerdict eye_identity_pair_verdict(int left, int assigned_first, int assigned_second) noexcept {
    if (left < 0 || left > 1) return EyeIdentityVerdict::abstain;
    if (assigned_first < 0 || assigned_second < 0 || assigned_first > 1 || assigned_second > 1 ||
        assigned_first == assigned_second) return EyeIdentityVerdict::unassigned;
    const int first_eye = left == 0 ? 0 : 1;
    return assigned_first == first_eye && assigned_second == (first_eye ^ 1)
        ? EyeIdentityVerdict::agree : EyeIdentityVerdict::disagree;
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

// NGX "ViewToClipMatrix" is a row-major float[16]. Row-vector matrices keep
// the off-centre terms in m[8]/m[9] with w in m[11]; column-vector matrices
// keep them in m[2]/m[6] with w in m[14]. Anything else is rejected.
inline GazeProjection gaze_projection_from_ngx_matrix(const float* m) {
    if (!m) return {};
    auto row = gaze_projection_from_matrix(m);
    if (row.valid) return row;
    float transposed[16]{};
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c) transposed[c * 4 + r] = m[r * 4 + c];
    return gaze_projection_from_matrix(transposed);
}

// Base X offsets of one evaluation's NGX subrects, in that resource's pixels.
struct EyeIdentitySubrects {
    std::uint32_t render_width{}, render_height{}, output_width{}, output_height{};
    std::uint32_t color_x{}, depth_x{}, mv_x{}, output_x{};
    bool valid{};
};

// A subrect in the right half of a side-by-side atlas is the right eye. A view
// at X = 0 is not evidence by itself: an ordinary full-frame view looks alike.
inline int eye_from_atlas_subrect(const EyeIdentitySubrects& s) noexcept {
    if (!s.valid || s.render_width == 0U || s.output_width == 0U) return -1;
    const auto input_x = (std::max)({s.color_x, s.depth_x, s.mv_x});
    if (2ULL * input_x >= s.render_width || 2ULL * s.output_x >= s.output_width) return 1;
    return -1;
}

// Two same-sized views with different input X offsets: smaller X is left.
inline int left_view_from_atlas_offsets(const EyeIdentitySubrects& first, const EyeIdentitySubrects& second) noexcept {
    if (!first.valid || !second.valid || first.render_width != second.render_width ||
        first.render_height != second.render_height || first.output_width != second.output_width) return -1;
    const auto a = (std::max)(first.color_x, first.output_x), b = (std::max)(second.color_x, second.output_x);
    if (a == b) return -1;
    return a < b ? 0 : 1;
}

// Depth disparity search result for a pair of views (first = A, second = B).
// Shifts are the horizontal offset s (in thumbnail pixels) that best matches
// A(x) with B(x + s). A nearer surface moves further left in the right image,
// so s_near < s_far means A is the left view.
struct EyeIdentityDisparity {
    float near_shift{}, far_shift{};
    float near_margin{}, far_margin{}; // best cost versus the runner-up, normalised
    std::uint32_t near_tiles{}, far_tiles{};
    bool valid{};
};
struct EyeIdentityDisparityDecision { int left{-1}; bool shared_camera{}; };
inline EyeIdentityDisparityDecision left_view_from_depth_disparity(const EyeIdentityDisparity& d) noexcept {
    EyeIdentityDisparityDecision result{};
    if (!d.valid || !std::isfinite(d.near_shift) || !std::isfinite(d.far_shift) || !std::isfinite(d.near_margin))
        return result;
    if (d.near_tiles < 8U || d.near_margin < 0.05F) return result;
    const float difference = d.near_shift - d.far_shift;
    if (std::abs(d.near_shift) < 0.5F && std::abs(difference) < 0.5F) {
        result.shared_camera = true;
        return result;
    }
    // One pixel apart is within rounding of the tile search; those calls were
    // the wrong ones in games.
    if (std::abs(difference) < 2.F) return result;
    result.left = difference < 0.F ? 0 : 1;
    return result;
}

// Normalised cross-correlation of two equal-sized single-channel thumbnails,
// searching small integer offsets of the second. Returns -1 when either image
// has no contrast.
inline float eye_identity_thumbnail_ncc(const float* a, const float* b, unsigned width, unsigned height,
    int max_offset = 2) noexcept {
    if (!a || !b || width < 8U || height < 8U) return -1.F;
    float best = -1.F;
    for (int oy = -max_offset; oy <= max_offset; ++oy)
        for (int ox = -max_offset; ox <= max_offset; ++ox) {
            double sa{}, sb{}, saa{}, sbb{}, sab{};
            unsigned n{};
            for (unsigned y = static_cast<unsigned>(max_offset); y + max_offset < height; ++y)
                for (unsigned x = static_cast<unsigned>(max_offset); x + max_offset < width; ++x) {
                    const double va = a[y * width + x];
                    const double vb = b[(y + oy) * width + (x + ox)];
                    sa += va; sb += vb; saa += va * va; sbb += vb * vb; sab += va * vb; ++n;
                }
            if (!n) continue;
            const double ma = sa / n, mb = sb / n;
            const double va = saa / n - ma * ma, vb = sbb / n - mb * mb;
            if (va <= 1e-10 || vb <= 1e-10) continue;
            const double ncc = (sab / n - ma * mb) / std::sqrt(va * vb);
            if (std::isfinite(ncc)) best = (std::max)(best, static_cast<float>(ncc));
        }
    return best;
}

// The same correlation from sums over n pixel pairs (the GPU thumbnail pass).
inline float eye_identity_ncc_from_sums(double n, double sa, double sb, double saa, double sbb, double sab) noexcept {
    if (!(n >= 1.0)) return -1.F;
    const double ma = sa / n, mb = sb / n;
    const double va = saa / n - ma * ma, vb = sbb / n - mb * mb;
    if (!(va > 1e-10) || !(vb > 1e-10)) return -1.F;
    const double ncc = (sab / n - ma * mb) / std::sqrt(va * vb);
    return std::isfinite(ncc) ? static_cast<float>(ncc) : -1.F;
}

// Scores [output view][submitted eye]. Returns the eye of output view 0, or
// -1 unless one assignment wins by a clear margin over the other.
inline int eye_from_thumbnail_scores(const std::array<std::array<float, 2>, 2>& s, float margin = 0.1F) noexcept {
    for (const auto& row : s) for (const float v : row) if (!std::isfinite(v) || v < -1.F) return -1;
    const float straight = s[0][0] + s[1][1], crossed = s[0][1] + s[1][0];
    if ((std::max)(straight, crossed) < 0.6F) return -1;
    if (straight - crossed > margin) return 0;
    if (crossed - straight > margin) return 1;
    return -1;
}

// Motion vector vote for one view: counts of sampled pixels better explained
// by this view's vectors versus the other view's. Returns 1 when this view's
// own vectors win, 0 when the other view's win, -1 to abstain.
inline int motion_vector_vote(std::uint32_t own_better, std::uint32_t other_better, std::uint32_t minimum = 32U) noexcept {
    const auto total = static_cast<std::uint64_t>(own_better) + other_better;
    if (total < minimum) return -1;
    if (own_better * 3ULL >= other_better * 4ULL && own_better * 10ULL >= total * 6ULL) return 1;
    if (other_better * 3ULL >= own_better * 4ULL && other_better * 10ULL >= total * 6ULL) return 0;
    return -1;
}

// Thumbnail geometry shared by the GPU passes and their CPU decoders.
inline constexpr unsigned eye_identity_depth_width = 256U;
inline constexpr unsigned eye_identity_gradient_width = 96U;
inline constexpr unsigned eye_identity_disparity_shifts = 65U; // -32..+32
inline constexpr unsigned eye_identity_disparity_stride = eye_identity_disparity_shifts + 2U;
inline constexpr unsigned eye_identity_vote_points = 64U * 36U;
// Thumbnail height for a rectangle, keeping its aspect, or 0 if unusable.
inline unsigned eye_identity_thumb_height(unsigned width, unsigned height, unsigned thumb_width,
    unsigned multiple = 1U) noexcept {
    if (!width || !height || !thumb_width || !multiple) return 0U;
    auto h = static_cast<unsigned>((static_cast<std::uint64_t>(height) * thumb_width + width / 2U) / width);
    h = (std::min)(h, thumb_width);
    h -= h % multiple;
    return h >= 16U ? h : 0U;
}

// Disparity tiles from the GPU: per tile 65 costs (shift -32..+32), the mean
// nearness and its variance. Tiles with texture and a clear best shift are
// split into the nearest and farthest quarter by mean nearness.
inline EyeIdentityDisparity eye_identity_aggregate_disparity(const float* tiles, unsigned tile_count) noexcept {
    EyeIdentityDisparity result{};
    if (!tiles || !tile_count) return result;
    struct Tile { float mean, shift, margin; };
    std::array<Tile, 1024> good{};
    unsigned count{};
    for (unsigned t = 0; t < tile_count && count < good.size(); ++t) {
        const float* c = tiles + static_cast<std::size_t>(t) * eye_identity_disparity_stride;
        const float mean = c[eye_identity_disparity_shifts], variance = c[eye_identity_disparity_shifts + 1U];
        if (!std::isfinite(mean) || !std::isfinite(variance) || variance < 1e-6F) continue;
        unsigned best{};
        for (unsigned s = 1; s < eye_identity_disparity_shifts; ++s) if (c[s] < c[best]) best = s;
        if (!std::isfinite(c[best]) || c[best] >= 1e8F || best == 0U || best + 1U == eye_identity_disparity_shifts)
            continue;
        float second = 1e30F;
        for (unsigned s = 0; s < eye_identity_disparity_shifts; ++s)
            if ((s + 1U < best || s > best + 1U) && c[s] < second) second = c[s];
        if (!std::isfinite(second) || second >= 1e8F || second <= 0.F) continue;
        good[count++] = {mean, static_cast<float>(static_cast<int>(best) - 32), (second - c[best]) / second};
    }
    if (count < 8U) return result;
    std::sort(good.begin(), good.begin() + count, [](const Tile& a, const Tile& b) { return a.mean < b.mean; });
    const unsigned quarter = (std::max)(count / 4U, 2U);
    const auto median = [](std::array<float, 1024>& v, unsigned n) {
        std::nth_element(v.begin(), v.begin() + n / 2U, v.begin() + n);
        return v[n / 2U];
    };
    std::array<float, 1024> values{};
    for (unsigned i = 0; i < quarter; ++i) values[i] = good[count - 1U - i].shift;
    result.near_shift = median(values, quarter);
    for (unsigned i = 0; i < quarter; ++i) values[i] = good[count - 1U - i].margin;
    result.near_margin = median(values, quarter);
    for (unsigned i = 0; i < quarter; ++i) values[i] = good[i].shift;
    result.far_shift = median(values, quarter);
    for (unsigned i = 0; i < quarter; ++i) values[i] = good[i].margin;
    result.far_margin = median(values, quarter);
    result.near_tiles = result.far_tiles = quarter;
    // Near and far quarters must really differ in depth to split anything.
    result.valid = good[count - 1U].mean - good[0].mean > 1e-4F;
    return result;
}

// Sums GPU vote codes (bits 0-1 view A, bits 4-5 view B; 1 own, 2 other).
struct EyeIdentityVoteCounts { std::uint32_t own[2]{}, other[2]{}; };
inline EyeIdentityVoteCounts eye_identity_sum_votes(const std::uint32_t* votes, unsigned count) noexcept {
    EyeIdentityVoteCounts result{};
    if (!votes) return result;
    for (unsigned i = 0; i < count; ++i)
        for (unsigned view = 0; view < 2; ++view) {
            const auto code = (votes[i] >> (view * 4U)) & 3U;
            if (code == 1U) ++result.own[view];
            else if (code == 2U) ++result.other[view];
        }
    return result;
}

// Low-rate GPU sampling. A cycle starts at most once per period, or as soon
// as the previous one is read back during a burst: frame 1 is the first
// evaluation of view A and the next of a same-sized view B within 100 ms;
// frame 2 is A's and B's next evaluations. Submitted eye images are wanted
// once each shortly after frame 1. A cycle that stalls ends quietly. When A
// comes back before any B, the cycle is abandoned and the next one may start
// as soon as A's recording has finished, without waiting a period.
enum class EyeIdentityGpuStep : unsigned { none, first_a, first_b, second_a, second_b, abandon };
class EyeIdentityGpuSchedule {
public:
    static constexpr std::uint64_t pair_window_ms = 100U, quick_period_ms = 250U;
    explicit EyeIdentityGpuSchedule(std::uint64_t period_ms = 750U) noexcept : period_ms_(period_ms) {}
    // burst: cycles back to back. quick: the eyes are not decided yet, so
    // cycles come every quick_period_ms instead of the normal period.
    EyeIdentityGpuStep on_evaluation(std::uint64_t view, std::uint32_t width, std::uint32_t height,
        std::uint64_t now_ms, bool ready = true, bool burst = false, bool quick = false) noexcept {
        if (!view || !width || !height) return EyeIdentityGpuStep::none;
        if (stage_ != 0U && now_ms - started_ms_ > 1000U) stage_ = 0U;
        // A complete cycle whose results are in ends here, not at the timeout.
        if (stage_ == 5U && ready) stage_ = 0U;
        const auto period = quick ? (std::min)(period_ms_, quick_period_ms) : period_ms_;
        switch (stage_) {
        case 0U:
            if (!ready || (!burst && started_ms_ && now_ms - started_ms_ < period)) return EyeIdentityGpuStep::none;
            ++cycle_;
            started_ms_ = now_ms;
            [[fallthrough]];
        case 1U:
            view_a_ = view; width_ = width; height_ = height; a_ms_ = now_ms; eyes_ = 0U;
            stage_ = 2U;
            return EyeIdentityGpuStep::first_a;
        case 2U:
            if (view == view_a_) {
                if (now_ms - a_ms_ <= pair_window_ms) return EyeIdentityGpuStep::none;
                stage_ = 0U;
                started_ms_ = 0U;
                return EyeIdentityGpuStep::abandon;
            }
            if (width != width_ || height != height_ || now_ms - a_ms_ > pair_window_ms) return EyeIdentityGpuStep::none;
            view_b_ = view; b_ms_ = now_ms; stage_ = 3U;
            return EyeIdentityGpuStep::first_b;
        case 3U:
            if (now_ms - b_ms_ > 200U) { stage_ = 0U; return EyeIdentityGpuStep::none; }
            if (view != view_a_) return EyeIdentityGpuStep::none;
            stage_ = 4U;
            return EyeIdentityGpuStep::second_a;
        case 4U:
            if (now_ms - b_ms_ > 250U) { stage_ = 0U; return EyeIdentityGpuStep::none; }
            if (view != view_b_) return EyeIdentityGpuStep::none;
            stage_ = 5U;
            return EyeIdentityGpuStep::second_b;
        default:
            return EyeIdentityGpuStep::none;
        }
    }
    // True once per eye per cycle, within 100 ms after frame 1 completed.
    bool want_submission(unsigned eye, std::uint64_t now_ms) noexcept {
        if (eye > 1U || stage_ < 3U || now_ms - b_ms_ > 100U || (eyes_ & (1U << eye))) return false;
        eyes_ |= 1U << eye;
        return true;
    }
    // True while frame 2 or a submitted eye image can still arrive.
    bool waiting(std::uint64_t now_ms) const noexcept {
        if (stage_ == 2U) return now_ms - a_ms_ <= pair_window_ms;
        if (stage_ == 3U || stage_ == 4U) return now_ms - b_ms_ <= 250U;
        if (stage_ == 5U) return eyes_ != 3U && now_ms - b_ms_ <= 100U;
        return false;
    }
    std::uint64_t cycle() const noexcept { return cycle_; }
    std::uint64_t view_a() const noexcept { return view_a_; }
    std::uint64_t view_b() const noexcept { return view_b_; }
    void cancel() noexcept { stage_ = 0U; }

private:
    std::uint64_t period_ms_{};
    std::uint64_t cycle_{}, started_ms_{}, a_ms_{}, b_ms_{};
    std::uint64_t view_a_{}, view_b_{};
    std::uint32_t width_{}, height_{};
    unsigned stage_{}, eyes_{};
};

// Cost of the GPU eye identity signals, per API (0 D3D12, 1 D3D11). GPU time
// is measured with timestamp queries around the recorded passes; CPU time
// covers recording on the game's thread and decoding results. Diagnostic only.
struct EyeIdentityGpuCost {
    std::atomic<std::uint64_t> cycles{}, results{}, timed_out{};
    std::atomic<std::uint64_t> gpu_samples{}, gpu_ns{}, gpu_max_ns{};
    std::atomic<std::uint64_t> record_calls{}, record_ns{}, record_max_ns{};
    std::atomic<std::uint64_t> decode_calls{}, decode_ns{}, decode_max_ns{};
    std::atomic<std::uint64_t> private_bytes{};
    // Per signal (depth disparity, thumbnail match, motion vector vote): GPU
    // and CPU recording time summed over the cycles whose passes were all
    // timed, and the largest GPU time of one cycle.
    std::atomic<std::uint64_t> signal_cycles{};
    std::array<std::atomic<std::uint64_t>, 3> signal_gpu_ns{}, signal_gpu_max_ns{}, signal_record_ns{};
    // Thumbnail comparisons done by the GPU pass, and on the CPU when that
    // pass could not be recorded.
    std::atomic<std::uint64_t> compare_gpu{}, compare_cpu{};
};
inline std::array<EyeIdentityGpuCost, 2> eye_identity_gpu_costs{};
inline void eye_identity_cost_add(std::atomic<std::uint64_t>& calls, std::atomic<std::uint64_t>& total,
    std::atomic<std::uint64_t>& maximum, std::uint64_t ns) noexcept {
    calls.fetch_add(1U, std::memory_order_relaxed);
    total.fetch_add(ns, std::memory_order_relaxed);
    auto seen = maximum.load(std::memory_order_relaxed);
    while (ns > seen && !maximum.compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {}
}
// One line per API that has run: per-cycle GPU time (all passes of one
// sample), per-call CPU recording time and per-cycle CPU decode time.
inline std::string eye_identity_gpu_cost_summary(const char* separator = "\n") {
    std::string out;
    const char* names[2]{"d3d12", "d3d11"};
    const auto average = [](std::uint64_t total, std::uint64_t count) {
        return count ? static_cast<double>(total) / static_cast<double>(count) / 1000.0 : 0.0;
    };
    for (unsigned api = 0; api < 2U; ++api) {
        const auto& c = eye_identity_gpu_costs[api];
        const auto cycles = c.cycles.load(std::memory_order_relaxed);
        const auto bytes = c.private_bytes.load(std::memory_order_relaxed);
        if (!cycles && !bytes) continue;
        char line[400]{};
        std::snprintf(line, sizeof(line),
            "gpu_cost %s cycles=%llu results=%llu timed_out=%llu gpu_us_avg=%.1f gpu_us_max=%.1f gpu_samples=%llu "
            "record_us_avg=%.1f record_us_max=%.1f decode_us_avg=%.1f decode_us_max=%.1f private_kb=%llu",
            names[api], static_cast<unsigned long long>(cycles),
            static_cast<unsigned long long>(c.results.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(c.timed_out.load(std::memory_order_relaxed)),
            average(c.gpu_ns.load(std::memory_order_relaxed), c.gpu_samples.load(std::memory_order_relaxed)),
            static_cast<double>(c.gpu_max_ns.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<unsigned long long>(c.gpu_samples.load(std::memory_order_relaxed)),
            average(c.record_ns.load(std::memory_order_relaxed), c.record_calls.load(std::memory_order_relaxed)),
            static_cast<double>(c.record_max_ns.load(std::memory_order_relaxed)) / 1000.0,
            average(c.decode_ns.load(std::memory_order_relaxed), c.decode_calls.load(std::memory_order_relaxed)),
            static_cast<double>(c.decode_max_ns.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<unsigned long long>((bytes + 1023U) / 1024U));
        if (!out.empty()) out += separator;
        out += line;
        const auto signal_cycles = c.signal_cycles.load(std::memory_order_relaxed);
        if (!signal_cycles) continue;
        const char* signals[3]{"depth_disparity", "thumbnail_match", "motion_vector_vote"};
        for (unsigned s = 0; s < 3U; ++s) {
            std::snprintf(line, sizeof(line), "gpu_cost %s %s gpu_us_avg=%.1f gpu_us_max=%.1f record_us_per_cycle=%.1f",
                names[api], signals[s], average(c.signal_gpu_ns[s].load(std::memory_order_relaxed), signal_cycles),
                static_cast<double>(c.signal_gpu_max_ns[s].load(std::memory_order_relaxed)) / 1000.0,
                average(c.signal_record_ns[s].load(std::memory_order_relaxed), signal_cycles));
            out += separator;
            out += line;
        }
        std::snprintf(line, sizeof(line), "gpu_cost %s thumbnail_compare gpu=%llu cpu=%llu", names[api],
            static_cast<unsigned long long>(c.compare_gpu.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(c.compare_cpu.load(std::memory_order_relaxed)));
        out += separator;
        out += line;
    }
    return out;
}

// Groups of signals that rest on the same kind of evidence. A decision needs
// two groups, so one idea never counts twice.
enum class EyeIdentityGroup : unsigned { image, scene, camera, layout, order, count };
inline constexpr unsigned eye_identity_group_count = static_cast<unsigned>(EyeIdentityGroup::count);
inline EyeIdentityGroup eye_identity_signal_group(EyeIdentitySignal signal) noexcept {
    switch (signal) {
    case EyeIdentitySignal::thumbnail_match: case EyeIdentitySignal::resource_identity: return EyeIdentityGroup::image;
    case EyeIdentitySignal::depth_disparity: case EyeIdentitySignal::motion_vector_vote: return EyeIdentityGroup::scene;
    case EyeIdentitySignal::camera_position: case EyeIdentitySignal::projection: case EyeIdentitySignal::ngx_projection:
    case EyeIdentitySignal::host_declared: return EyeIdentityGroup::camera;
    case EyeIdentitySignal::atlas_subrect: return EyeIdentityGroup::layout;
    default: return EyeIdentityGroup::order;
    }
}
inline const char* eye_identity_group_name(EyeIdentityGroup group) noexcept {
    switch (group) {
    case EyeIdentityGroup::image: return "image";
    case EyeIdentityGroup::scene: return "scene";
    case EyeIdentityGroup::camera: return "camera";
    case EyeIdentityGroup::layout: return "layout";
    default: return "order";
    }
}
// Error rate a check starts with, before it has been compared with the
// others. 0.5 means the check says nothing about which eye is which: the
// motion vector vote only tells whether a view's vectors belong to its own
// image, which holds for either eye assignment.
inline float eye_identity_prior_error(EyeIdentitySignal signal) noexcept {
    switch (signal) {
    case EyeIdentitySignal::thumbnail_match: return 0.02F;
    case EyeIdentitySignal::resource_identity: case EyeIdentitySignal::camera_position:
    case EyeIdentitySignal::projection: case EyeIdentitySignal::ngx_projection:
    case EyeIdentitySignal::host_declared: return 0.05F;
    case EyeIdentitySignal::depth_disparity: return 0.1F;
    case EyeIdentitySignal::atlas_subrect: return 0.15F;
    case EyeIdentitySignal::release_order: case EyeIdentitySignal::single_handle_alternation: return 0.25F;
    default: return 0.5F;
    }
}

// Combined vote on the current assignment. Verdicts are relative to it:
// a disagreement is a vote to swap the two eyes, an agreement a vote to keep
// them. Each check's vote is weighted by log((1 - e) / e), where e is its
// error rate, learned from how often it disagrees with the other groups when
// they are clear. Only each check's last 16 verdicts within 2 s count, so a
// per-frame check cannot outvote a slow one, and a group's score is capped.
// Swapping needs two groups for it and a clear total, and a clear image
// match against it vetoes. Evidence from before a mapping change is ignored.
class EyeIdentityVote {
public:
    static constexpr std::uint64_t window_ms = 2000U;
    static constexpr float group_cap = 4.F, group_clear = 1.F, total_clear = 3.F, image_veto = 1.5F;
    static constexpr float learn_clear = 2.F, learn_prior = 20.F;
    // A group pushes a swap only when this share of its recent verdicts says
    // swap: in some games a check splits about evenly, and its average must
    // not move the eyes. A group with at least min_split verdicts between the
    // two shares is inconsistent.
    static constexpr float consistent_share = 0.85F;
    static constexpr unsigned min_split = 4U;
    // One group alone may keep the eyes with this many unanimous verdicts;
    // image match alone may swap them with swap_alone.
    static constexpr unsigned keep_alone = 4U, swap_alone = 6U;
    struct Scores {
        std::array<float, eye_identity_group_count> group{};
        std::array<float, eye_identity_group_count> swap_share{};
        std::array<unsigned, eye_identity_group_count> verdicts{};
        float total{};
        unsigned swap_groups{}, keep_groups{};
        bool inconsistent{};
    };

    void add(EyeIdentitySignal signal, EyeIdentityVerdict verdict, std::uint64_t now_ms) noexcept {
        if (verdict != EyeIdentityVerdict::agree && verdict != EyeIdentityVerdict::disagree) return;
        if (eye_identity_prior_error(signal) >= 0.5F) return;
        const auto index = static_cast<unsigned>(signal);
        const bool swap = verdict == EyeIdentityVerdict::disagree;
        // Learn this check's error rate against the other groups first.
        const float others = score(now_ms, eye_identity_signal_group(signal));
        if (std::abs(others) >= learn_clear) {
            auto& l = learned_[index];
            ++l.compared;
            if ((others > 0.F) != swap) ++l.wrong;
        }
        auto& r = recent_[index];
        r.entries[r.next] = {now_ms, swap};
        r.next = (r.next + 1U) % r.entries.size();
        if (r.count < r.entries.size()) ++r.count;
    }
    float error(EyeIdentitySignal signal) const noexcept {
        const float prior = eye_identity_prior_error(signal);
        if (prior >= 0.5F) return 0.5F;
        const auto& l = learned_[static_cast<unsigned>(signal)];
        const float e = (static_cast<float>(l.wrong) + prior * learn_prior) / (static_cast<float>(l.compared) + learn_prior);
        return std::clamp(e, 0.01F, 0.45F);
    }
    float weight(EyeIdentitySignal signal) const noexcept {
        const float e = error(signal);
        return e >= 0.5F ? 0.F : std::log((1.F - e) / e);
    }
    Scores scores(std::uint64_t now_ms) const noexcept {
        Scores s{};
        std::array<unsigned, eye_identity_group_count> swaps{}, keeps{};
        for (unsigned i = 0; i < eye_identity_signal_count; ++i) {
            const auto signal = static_cast<EyeIdentitySignal>(i);
            const auto g = static_cast<unsigned>(eye_identity_signal_group(signal));
            s.group[g] += contribution(signal, now_ms);
            if (weight(signal) > 0.F) count(signal, now_ms, swaps[g], keeps[g]);
        }
        for (unsigned i = 0; i < eye_identity_group_count; ++i) {
            auto& g = s.group[i];
            g = std::clamp(g, -group_cap, group_cap);
            s.total += g;
            const unsigned n = swaps[i] + keeps[i];
            s.verdicts[i] = n;
            s.swap_share[i] = n ? static_cast<float>(swaps[i]) / static_cast<float>(n) : 0.F;
            if (g >= group_clear && s.swap_share[i] >= consistent_share) ++s.swap_groups;
            if (g <= -group_clear) ++s.keep_groups;
            if (n >= min_split && s.swap_share[i] > 1.F - consistent_share && s.swap_share[i] < consistent_share)
                s.inconsistent = true;
        }
        return s;
    }
    // 1: swap the eyes, 0: keep them, -1: not decided.
    int decision(std::uint64_t now_ms) const noexcept {
        const auto s = scores(now_ms);
        const auto image = static_cast<unsigned>(EyeIdentityGroup::image);
        bool against_swap{}, against_keep{};
        for (unsigned i = 0; i < eye_identity_group_count; ++i) {
            against_swap |= s.group[i] <= -group_clear;
            against_keep |= s.group[i] >= group_clear;
        }
        // Image match is the most reliable check: unanimous, it may swap alone.
        const bool image_alone = s.verdicts[image] >= swap_alone && s.swap_share[image] == 1.F &&
            s.group[image] >= group_clear && !against_swap;
        if (s.group[image] > -image_veto && ((s.swap_groups >= 2U && s.total >= total_clear) || image_alone)) return 1;
        if (s.keep_groups >= 2U && s.total <= -total_clear) return 0;
        // Keeping the evaluation order needs one unanimous group, so games
        // where only one check answers still confirm their eyes quickly.
        if (!against_keep)
            for (unsigned i = 0; i < eye_identity_group_count; ++i)
                if (s.verdicts[i] >= keep_alone && s.swap_share[i] == 0.F && s.group[i] <= -group_clear) return 0;
        return -1;
    }
    // A check that is rarely wrong (image match, atlas position) contradicts
    // the mapping and no check supports it: the eyes may be swapped
    // provisionally, before the vote decides. Returns the signal, or
    // eye_identity_signal_count for none.
    unsigned provisional(std::uint64_t now_ms) const noexcept {
        unsigned found = eye_identity_signal_count;
        for (unsigned i = 0; i < eye_identity_signal_count; ++i) {
            const auto signal = static_cast<EyeIdentitySignal>(i);
            if (weight(signal) <= 0.F) continue;
            unsigned swap{}, keep{};
            count(signal, now_ms, swap, keep);
            if (keep) return eye_identity_signal_count;
            if (swap && found == eye_identity_signal_count &&
                (signal == EyeIdentitySignal::thumbnail_match || signal == EyeIdentitySignal::atlas_subrect)) found = i;
        }
        return found;
    }
    // Verdicts before now were given against another assignment.
    void restart(std::uint64_t now_ms) noexcept { window_start_ = now_ms; }

private:
    struct Entry { std::uint64_t ms{}; bool swap{}; };
    struct Recent { std::array<Entry, 16> entries{}; unsigned next{}, count{}; };
    struct Learned { std::uint64_t compared{}, wrong{}; };
    void count(EyeIdentitySignal signal, std::uint64_t now_ms, unsigned& swap, unsigned& keep) const noexcept {
        const auto& r = recent_[static_cast<unsigned>(signal)];
        for (unsigned i = 0; i < r.count; ++i) {
            const auto& e = r.entries[i];
            if (e.ms < window_start_ || e.ms > now_ms || now_ms - e.ms > window_ms) continue;
            ++(e.swap ? swap : keep);
        }
    }
    float contribution(EyeIdentitySignal signal, std::uint64_t now_ms) const noexcept {
        unsigned swap{}, keep{};
        count(signal, now_ms, swap, keep);
        if (!swap && !keep) return 0.F;
        return weight(signal) * (static_cast<float>(swap) - static_cast<float>(keep)) /
            static_cast<float>((std::max)(swap + keep, 2U));
    }
    float score(std::uint64_t now_ms, EyeIdentityGroup skip) const noexcept {
        std::array<float, eye_identity_group_count> group{};
        for (unsigned i = 0; i < eye_identity_signal_count; ++i) {
            const auto signal = static_cast<EyeIdentitySignal>(i);
            const auto g = eye_identity_signal_group(signal);
            if (g != skip) group[static_cast<unsigned>(g)] += contribution(signal, now_ms);
        }
        float total{};
        for (const float g : group) total += std::clamp(g, -group_cap, group_cap);
        return total;
    }
    std::array<Recent, eye_identity_signal_count> recent_{};
    std::array<Learned, eye_identity_signal_count> learned_{};
    std::uint64_t window_start_{};
};

// Bursts: when the eyes may have just changed (a check disagreed, a DLSS
// feature was created or released, an output changed size or the mapping
// changed), GPU cycles run back to back instead of once per period, and the
// markers, when in use, check at their next frame. A burst ends after five
// clean cycles in a row or after 2 s. Lock-protected; never calls out.
enum class EyeIdentityBurstReason : unsigned { disagreement, feature_created, feature_released, size_changed, remapped, count };
class EyeIdentityBurst {
public:
    static constexpr std::uint64_t limit_ms = 2000U;
    static constexpr unsigned clean_cycles = 5U;
    void trigger(EyeIdentityBurstReason reason, std::uint64_t now_ms) noexcept {
        std::lock_guard lock(mutex_);
        ++reasons_[static_cast<unsigned>(reason)];
        expire_locked(now_ms);
        if (active_) return;
        // A burst that just ran out on disagreements does not restart on more
        // of them at once; other reasons always start one.
        if (reason == EyeIdentityBurstReason::disagreement && timeout_ms_ && now_ms - timeout_ms_ < limit_ms) return;
        active_ = true;
        started_ms_ = now_ms;
        clean_ = 0U;
        ++bursts_;
        marker_requests_.fetch_add(1U, std::memory_order_relaxed);
    }
    bool active(std::uint64_t now_ms) noexcept {
        std::lock_guard lock(mutex_);
        expire_locked(now_ms);
        return active_;
    }
    // A GPU cycle ended: decided says it gave at least one verdict, disagreed
    // that one of them was against the current assignment.
    void cycle_finished(bool decided, bool disagreed, std::uint64_t now_ms) noexcept {
        std::lock_guard lock(mutex_);
        expire_locked(now_ms);
        if (!active_) return;
        ++cycles_;
        if (disagreed) clean_ = 0U;
        else if (decided) ++clean_;
        if (clean_ < clean_cycles) return;
        active_ = false;
        const auto ms = now_ms - started_ms_;
        ++settled_; settle_total_ms_ += ms; settle_last_ms_ = ms; settle_max_ms_ = (std::max)(settle_max_ms_, ms);
    }
    // The checks split, so more cycles will not settle it: end the burst.
    void inconsistent(std::uint64_t now_ms) noexcept {
        std::lock_guard lock(mutex_);
        expire_locked(now_ms);
        if (!active_) return;
        active_ = false;
        ++inconsistent_;
        timeout_ms_ = now_ms; // like a timeout: disagreements do not restart it at once
    }
    // The vote swapped the eyes; the burst goes on until that settles.
    void swapped(std::uint64_t now_ms) noexcept {
        std::lock_guard lock(mutex_);
        expire_locked(now_ms);
        if (!active_) { active_ = true; started_ms_ = now_ms; ++bursts_; }
        const auto ms = now_ms - started_ms_;
        ++swaps_; swap_total_ms_ += ms; swap_last_ms_ = ms; swap_max_ms_ = (std::max)(swap_max_ms_, ms);
        clean_ = 0U;
    }
    std::uint64_t marker_requests() const noexcept { return marker_requests_.load(std::memory_order_relaxed); }
    void reset() noexcept {
        std::lock_guard lock(mutex_);
        active_ = false;
        started_ms_ = timeout_ms_ = 0U;
        clean_ = 0U;
        bursts_ = cycles_ = settled_ = timeouts_ = swaps_ = inconsistent_ = 0U;
        settle_total_ms_ = settle_last_ms_ = settle_max_ms_ = swap_total_ms_ = swap_last_ms_ = swap_max_ms_ = 0U;
        reasons_ = {};
    }
    std::string summary(std::uint64_t now_ms) {
        std::lock_guard lock(mutex_);
        expire_locked(now_ms);
        const auto average = [](std::uint64_t total, std::uint64_t count) {
            return count ? static_cast<double>(total) / static_cast<double>(count) : 0.0;
        };
        char line[400]{};
        std::snprintf(line, sizeof(line),
            "burst count=%llu active=%u cycles=%llu settled=%llu timeouts=%llu settle_ms_avg=%.0f settle_ms_max=%llu "
            "settle_ms_last=%llu swap_ms_avg=%.0f swap_ms_max=%llu swap_ms_last=%llu trigger_disagreement=%llu "
            "trigger_created=%llu trigger_released=%llu trigger_size=%llu trigger_remap=%llu inconsistent=%llu",
            static_cast<unsigned long long>(bursts_), active_ ? 1U : 0U, static_cast<unsigned long long>(cycles_),
            static_cast<unsigned long long>(settled_), static_cast<unsigned long long>(timeouts_),
            average(settle_total_ms_, settled_), static_cast<unsigned long long>(settle_max_ms_),
            static_cast<unsigned long long>(settle_last_ms_), average(swap_total_ms_, swaps_),
            static_cast<unsigned long long>(swap_max_ms_), static_cast<unsigned long long>(swap_last_ms_),
            static_cast<unsigned long long>(reasons_[0]), static_cast<unsigned long long>(reasons_[1]),
            static_cast<unsigned long long>(reasons_[2]), static_cast<unsigned long long>(reasons_[3]),
            static_cast<unsigned long long>(reasons_[4]), static_cast<unsigned long long>(inconsistent_));
        return line;
    }

private:
    void expire_locked(std::uint64_t now_ms) noexcept {
        if (!active_ || now_ms - started_ms_ <= limit_ms) return;
        active_ = false;
        ++timeouts_;
        timeout_ms_ = now_ms;
    }
    std::mutex mutex_;
    bool active_{};
    std::uint64_t started_ms_{}, timeout_ms_{};
    unsigned clean_{};
    std::uint64_t bursts_{}, cycles_{}, settled_{}, timeouts_{}, swaps_{}, inconsistent_{};
    std::uint64_t settle_total_ms_{}, settle_last_ms_{}, settle_max_ms_{};
    std::uint64_t swap_total_ms_{}, swap_last_ms_{}, swap_max_ms_{};
    std::array<std::uint64_t, static_cast<unsigned>(EyeIdentityBurstReason::count)> reasons_{};
    std::atomic<std::uint64_t> marker_requests_{};
};
inline EyeIdentityBurst eye_identity_burst;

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

// Per-evaluation inputs that the backend knows before calling the crop solver.
// The evaluation number is unique per DLSS evaluation and keys deduplication
// when there is no Streamline frame token.
struct EyeIdentityEvaluationInputs {
    std::uint64_t view{}, evaluation{};
    EyeIdentitySubrects subrects{};
    GazeProjection ngx_projection{};
};
inline thread_local EyeIdentityEvaluationInputs active_eye_identity_inputs{};
inline std::atomic<std::uint64_t> eye_identity_evaluation_sequence{};
class ScopedEyeIdentityInputs {
    EyeIdentityEvaluationInputs previous_;
public:
    ScopedEyeIdentityInputs(std::uint64_t view, const EyeIdentitySubrects& subrects,
        const GazeProjection& ngx_projection = {}) noexcept : previous_(active_eye_identity_inputs) {
        active_eye_identity_inputs = {view, eye_identity_evaluation_sequence.fetch_add(1U, std::memory_order_relaxed) + 1U,
            subrects, ngx_projection};
    }
    ~ScopedEyeIdentityInputs() { active_eye_identity_inputs = previous_; }
    ScopedEyeIdentityInputs(const ScopedEyeIdentityInputs&) = delete;
    ScopedEyeIdentityInputs& operator=(const ScopedEyeIdentityInputs&) = delete;
};

class EyeIdentityLedger {
public:
    // Atlas position and the evaluation-order checks are not counted for a
    // short while after the mapping changes: they compare each evaluation with
    // the mapping of that moment, and a mapping that is being replaced (two
    // marker results in quick succession at startup) is not a real
    // disagreement. This does not slow down noticing a real swap.
    static constexpr std::uint64_t settle_ms = 250U;
    // Time of the calls that follow; set by the caller under its lock.
    void set_now(std::uint64_t now_ms) noexcept { now_ms_ = now_ms; }
    // The current mapping's identity. Returns true when it changed from a
    // known one: verdicts given against the old mapping stop counting.
    bool note_mapping(std::uint64_t key, std::uint64_t now_ms) noexcept {
        if (has_mapping_ && key == mapping_key_) return false;
        const bool changed = has_mapping_;
        has_mapping_ = true;
        mapping_key_ = key;
        if (changed) {
            settle_until_ms_ = now_ms + settle_ms;
            vote_.restart(now_ms);
        }
        return changed;
    }
    std::uint64_t mapping_key() const noexcept { return mapping_key_; }
    // True once after a verdict against the current mapping from a check that
    // can start a burst (every group except evaluation order).
    bool take_burst_request() noexcept {
        const bool requested = burst_request_;
        burst_request_ = false;
        return requested;
    }
    EyeIdentityVote& vote() noexcept { return vote_; }
    const EyeIdentityVote& vote() const noexcept { return vote_; }
    std::uint64_t settle_skipped() const noexcept { return settle_skipped_; }
    // A disagreement from the signal after since_ms.
    bool disagreed_since(EyeIdentitySignal signal, std::uint64_t since_ms) const noexcept {
        return last_disagree_ms_[static_cast<unsigned>(signal)] > since_ms;
    }
    // Latest submitted XR FOVs, used by the projection signals.
    void set_xr_projections(const std::array<GazeProjection, 2>& xr, std::uint64_t now_ms) noexcept {
        xr_ = xr; xr_ms_ = now_ms;
    }
    bool xr_fresh(std::uint64_t now_ms) const noexcept { return xr_ms_ && now_ms >= xr_ms_ && now_ms - xr_ms_ <= 1000; }
    const std::array<GazeProjection, 2>& xr_projections() const noexcept { return xr_; }

    // Streamline camera position and projection (Phase 0). Returns whether a
    // signal disagreed, for rate-limited logging.
    bool observe(const EyeIdentityObservation& o) noexcept {
        if (!o.view) return false;
        // Several passes (SR, NR) can observe one evaluation. Count it once.
        for (const auto& r : recent_)
            if (o.frame && r.view == o.view && r.frame == o.frame) return false;
        bool disagreement{};
        if (o.now_ms >= xr_ms_ && o.now_ms - xr_ms_ <= 1000) {
            const int eye = eye_from_projection_center(o.projection, xr_);
            disagreement |= count(EyeIdentitySignal::projection,
                eye_identity_view_verdict(eye, o.assigned_eye), o.calibrated);
        }
        if (o.pose.valid && o.frame) {
            const Recent* other{};
            for (const auto& r : recent_)
                if (r.view && r.view != o.view && r.frame == o.frame && r.pose.valid &&
                    o.now_ms >= r.ms && o.now_ms - r.ms <= 100) other = &r;
            if (other) {
                // left == 0: the earlier view is left.
                const int left = left_view_from_camera_positions(other->pose, o.pose);
                disagreement |= count(EyeIdentitySignal::camera_position,
                    eye_identity_pair_verdict(left, other->assigned_eye, o.assigned_eye),
                    o.calibrated && other->calibrated);
            }
        }
        remember(o);
        return disagreement;
    }

    // Records one verdict for a view, at most once per (signal, view, key).
    // A zero key is never deduplicated.
    bool record_view(EyeIdentitySignal signal, std::uint64_t view, std::uint64_t key, int eye, int assigned,
        bool calibrated) noexcept {
        if (!claim(signal, view, key)) return false;
        return count(signal, eye_identity_view_verdict(eye, assigned), calibrated);
    }
    // Records a pair verdict once per (signal, key of the later view).
    bool record_pair(EyeIdentitySignal signal, int left, int assigned_first, int assigned_second,
        bool calibrated) noexcept {
        return count(signal, eye_identity_pair_verdict(left, assigned_first, assigned_second), calibrated);
    }
    bool record(EyeIdentitySignal signal, EyeIdentityVerdict verdict, bool calibrated) noexcept {
        return count(signal, verdict, calibrated);
    }
    // True the first time (signal, view, key) is seen; a zero key always passes.
    bool first_time(EyeIdentitySignal signal, std::uint64_t view, std::uint64_t key) noexcept {
        return claim(signal, view, key);
    }

    // Atlas subrects: a single view in the right half is the right eye; two
    // same-sized views evaluated within 100 ms with different X offsets are
    // ordered left to right. Each view is paired at most once.
    bool observe_atlas(std::uint64_t view, std::uint64_t key, std::uint64_t now_ms, const EyeIdentitySubrects& subrects,
        int assigned, bool calibrated) noexcept {
        if (!view || !subrects.valid || !claim(EyeIdentitySignal::atlas_subrect, view, key)) return false;
        bool disagreement = count(EyeIdentitySignal::atlas_subrect,
            eye_identity_view_verdict(eye_from_atlas_subrect(subrects), assigned), calibrated);
        AtlasRecent* other{};
        for (auto& r : atlas_)
            if (r.view && r.view != view && !r.paired && now_ms >= r.ms && now_ms - r.ms <= 100 &&
                (!other || r.ms > other->ms)) other = &r;
        if (other) {
            const int left = left_view_from_atlas_offsets(other->subrects, subrects);
            if (left >= 0) {
                disagreement |= count(EyeIdentitySignal::atlas_subrect,
                    eye_identity_pair_verdict(left, other->assigned, assigned), calibrated && other->calibrated);
                other->paired = true;
            }
        }
        AtlasRecent* slot = &atlas_[0];
        for (auto& r : atlas_) {
            if (r.view == view) { slot = &r; break; }
            if (r.ms < slot->ms) slot = &r;
        }
        *slot = {view, now_ms, subrects, assigned, calibrated, other != nullptr};
        return disagreement;
    }

    // Release order. Times are microseconds on one clock. Each release closes
    // a segment that started at the previous release: a segment with exactly
    // one evaluation belongs to the released eye. Two or more evaluations, a
    // release that covers both eyes (one side-by-side swapchain) or a stale
    // gap abstain.
    bool note_release(std::uint32_t eye_mask, std::uint64_t now_us) noexcept {
        bool disagreement{};
        if (has_release_ && now_us >= last_release_.us && now_us - last_release_.us <= 1'000'000ULL) {
            unsigned in_segment{};
            for (unsigned i = 0; i < evaluation_count_; ++i)
                if (evaluations_[i].us > last_release_.us && evaluations_[i].us <= now_us) ++in_segment;
            const bool single_eye = eye_mask == 1U || eye_mask == 2U;
            for (unsigned i = 0; i < evaluation_count_; ++i) {
                const auto& e = evaluations_[i];
                if (e.us <= last_release_.us || e.us > now_us) continue;
                const int eye = single_eye && in_segment == 1U ? (eye_mask == 1U ? 0 : 1) : -1;
                if (eye >= 0) note_view_eye(e.view, eye);
                disagreement |= count(EyeIdentitySignal::release_order,
                    eye_identity_view_verdict(eye, e.assigned), e.calibrated);
            }
        }
        // Evaluations at or before this release are resolved or too old.
        unsigned kept{};
        for (unsigned i = 0; i < evaluation_count_; ++i)
            if (evaluations_[i].us > now_us) evaluations_[kept++] = evaluations_[i];
        evaluation_count_ = kept;
        last_release_ = {eye_mask, now_us};
        has_release_ = true;
        return disagreement;
    }
    // Notes an evaluation for release order. When this handle has been seen on
    // both eyes, also predicts it as the opposite of the last released eye.
    bool note_evaluation(std::uint64_t view, std::uint64_t now_us, int assigned, bool calibrated) noexcept {
        if (!view) return false;
        bool disagreement{};
        if (has_release_ && view_eyes(view) == 3U && now_us >= last_release_.us &&
            now_us - last_release_.us <= 1'000'000ULL) {
            const int predicted = last_release_.mask == 1U ? 1 : last_release_.mask == 2U ? 0 : -1;
            disagreement = count(EyeIdentitySignal::single_handle_alternation,
                eye_identity_view_verdict(predicted, assigned), calibrated);
        }
        if (evaluation_count_ == evaluations_.size()) {
            std::move(evaluations_.begin() + 1, evaluations_.end(), evaluations_.begin());
            --evaluation_count_;
        }
        evaluations_[evaluation_count_++] = {view, now_us, assigned, calibrated};
        return disagreement;
    }
    std::uint32_t view_eyes(std::uint64_t view) const noexcept {
        for (const auto& v : view_eyes_) if (v.view == view) return v.mask;
        return 0U;
    }

    const EyeIdentitySignalCounts& counts(EyeIdentitySignal signal) const noexcept {
        return counts_[static_cast<unsigned>(signal)];
    }
    std::uint64_t shared_camera_abstains() const noexcept { return shared_camera_; }
    void note_shared_camera() noexcept { ++shared_camera_; }
    void reset() noexcept { *this = {}; }
    std::string summary(const char* separator = "\n") const {
        std::string out;
        char line[320]{};
        for (unsigned i = 0; i < eye_identity_signal_count; ++i) {
            const auto& c = counts_[i];
            std::snprintf(line, sizeof(line),
                "%s agree=%llu disagree=%llu abstain=%llu unassigned=%llu calibrated_agree=%llu calibrated_disagree=%llu last=%s "
                "weight=%.2f",
                eye_identity_signal_name(static_cast<EyeIdentitySignal>(i)),
                static_cast<unsigned long long>(c.agree), static_cast<unsigned long long>(c.disagree),
                static_cast<unsigned long long>(c.abstain), static_cast<unsigned long long>(c.unassigned),
                static_cast<unsigned long long>(c.calibrated_agree),
                static_cast<unsigned long long>(c.calibrated_disagree), verdict_name(c.last),
                vote_.weight(static_cast<EyeIdentitySignal>(i)));
            if (!out.empty()) out += separator;
            out += line;
            if (static_cast<EyeIdentitySignal>(i) == EyeIdentitySignal::depth_disparity) {
                std::snprintf(line, sizeof(line), " shared_camera=%llu", static_cast<unsigned long long>(shared_camera_));
                out += line;
            }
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
    struct Claim { unsigned signal{}; std::uint64_t view{}, key{}; };
    struct AtlasRecent {
        std::uint64_t view{}, ms{};
        EyeIdentitySubrects subrects{};
        int assigned{-1};
        bool calibrated{}, paired{};
    };
    struct Release { std::uint32_t mask{}; std::uint64_t us{}; };
    struct Evaluation { std::uint64_t view{}, us{}; int assigned{-1}; bool calibrated{}; };
    struct ViewEyes { std::uint64_t view{}; std::uint32_t mask{}; };

    bool claim(EyeIdentitySignal signal, std::uint64_t view, std::uint64_t key) noexcept {
        if (!key) return true;
        const auto s = static_cast<unsigned>(signal);
        for (const auto& c : claims_) if (c.signal == s && c.view == view && c.key == key) return false;
        claims_[next_claim_] = {s, view, key};
        next_claim_ = (next_claim_ + 1U) % claims_.size();
        return true;
    }
    void note_view_eye(std::uint64_t view, int eye) noexcept {
        ViewEyes* slot{};
        for (auto& v : view_eyes_) if (v.view == view) { slot = &v; break; }
        if (!slot) {
            slot = &view_eyes_[next_view_eyes_];
            next_view_eyes_ = (next_view_eyes_ + 1U) % view_eyes_.size();
            *slot = {view, 0U};
        }
        slot->mask |= 1U << eye;
    }
    bool count(EyeIdentitySignal signal, EyeIdentityVerdict verdict, bool calibrated) noexcept {
        if ((signal == EyeIdentitySignal::atlas_subrect || signal == EyeIdentitySignal::release_order ||
                signal == EyeIdentitySignal::single_handle_alternation) && now_ms_ < settle_until_ms_) {
            ++settle_skipped_;
            return false;
        }
        vote_.add(signal, verdict, now_ms_);
        if (verdict == EyeIdentityVerdict::disagree) last_disagree_ms_[static_cast<unsigned>(signal)] = now_ms_;
        if (verdict == EyeIdentityVerdict::disagree && eye_identity_signal_group(signal) != EyeIdentityGroup::order &&
            eye_identity_prior_error(signal) < 0.5F) burst_request_ = true;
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
    std::array<std::uint64_t, eye_identity_signal_count> last_disagree_ms_{};
    std::array<GazeProjection, 2> xr_{};
    std::uint64_t xr_ms_{};
    std::array<Recent, 8> recent_{};
    std::array<Claim, 64> claims_{};
    unsigned next_claim_{};
    std::array<AtlasRecent, 8> atlas_{};
    Release last_release_{};
    bool has_release_{};
    std::array<Evaluation, 16> evaluations_{};
    unsigned evaluation_count_{};
    std::array<ViewEyes, 8> view_eyes_{};
    unsigned next_view_eyes_{};
    std::uint64_t shared_camera_{};
    std::array<EyeIdentitySignalCounts, eye_identity_signal_count> counts_{};
    EyeIdentityVote vote_{};
    std::uint64_t now_ms_{}, settle_until_ms_{}, settle_skipped_{}, mapping_key_{};
    bool has_mapping_{}, burst_request_{};
};
} // namespace cheeky::foveated_dlss
