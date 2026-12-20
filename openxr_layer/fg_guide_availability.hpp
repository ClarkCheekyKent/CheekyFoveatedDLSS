#pragma once
#include "../shared/cheeky_fg_bridge.hpp"
#include <atomic>

namespace cheeky::fg {
// Observed at successive native stereo intervals, independently of which
// generation method is currently running. Written under capture_mutex.
class GuideAvailability {
public:
    CheekyFgGuideState state() const noexcept {return state_.load(std::memory_order_relaxed);}

    bool observe(bool matched) noexcept {
        if (matched) {
            missed_=0;
            if (matched_<3 && ++matched_==3) state_=CheekyFgGuideState::ready;
        } else {
            matched_=0;
            if (missed_<8 && ++missed_==8) state_=CheekyFgGuideState::unavailable;
        }
        if (state()==CheekyFgGuideState::unchecked) state_=CheekyFgGuideState::unavailable;
        return state()==CheekyFgGuideState::ready;
    }

    void reset() noexcept {
        matched_=missed_=0;
        state_=CheekyFgGuideState::unchecked;
    }

private:
    unsigned matched_{},missed_{};
    std::atomic<CheekyFgGuideState> state_{CheekyFgGuideState::unchecked};
};
}
