#pragma once

#include "spr/RayMasterSettings.hpp"
#include "spr/RoomRayBudget.hpp"
#include <algorithm>
#include <cstdint>

namespace sprbedrock::spr {

// Hysteresis based on the preceding complete room measurements. This is not a
// crash detector: it reduces repeated work when the room consistently costs many
// casts and gradually restores quality after several cheaper measurements.
class AdaptiveRayBudget final {
public:
    RayCounts apply(RayCounts requested) const noexcept {
        requested = clampRayCounts(requested);
        const unsigned basicFloor = std::min(requested.basic, 32u);
        const unsigned basicMaximum = std::min(requested.basic, 68u);
        const unsigned directionalMaximum = std::min(requested.directional, 68u);
        const unsigned factor = 4u - level_;
        requested.basic = std::max(basicFloor, basicMaximum * factor / 4u);
        requested.directional = std::max(32u, directionalMaximum * factor / 4u);
        return requested;
    }
    void observe(std::uint32_t casts) noexcept {
        // Thresholds track the room cap: only a measurement that hit the
        // hard ceiling counts as costly; comfortable runs (under ~70% of
        // the cap) gradually restore quality.
        if (casts >= RoomRayBudget::kLimit) {
            lowStreak_ = 0;
            if (++highStreak_ >= 2) {
                if (level_ < 2) ++level_;
                highStreak_ = 0;
            }
        } else if (casts < RoomRayBudget::kLimit * 7u / 10u) {
            highStreak_ = 0;
            if (++lowStreak_ >= 6) {
                if (level_ > 0) --level_;
                lowStreak_ = 0;
            }
        } else {
            highStreak_ = lowStreak_ = 0;
        }
    }
    void reset() noexcept { level_ = highStreak_ = lowStreak_ = 0; }
    unsigned level() const noexcept { return level_; }
private:
    unsigned level_ = 0;
    unsigned highStreak_ = 0;
    unsigned lowStreak_ = 0;
};

} // namespace sprbedrock::spr
