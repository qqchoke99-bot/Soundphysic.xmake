#pragma once

#include "spr/RayMasterSettings.hpp"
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
        // Quality floors never push a count above what the user configured:
        // min(request, 32) keeps the 32-ray floor for normal requests while
        // honouring slider values set below 32.
        const unsigned basicFloor = std::min(requested.basic, 32u);
        const unsigned directionalFloor = std::min(requested.directional, 32u);
        const unsigned basicMaximum = std::min(requested.basic, 68u);
        const unsigned directionalMaximum = std::min(requested.directional, 68u);
        const unsigned factor = 4u - level_;
        requested.basic = std::max(basicFloor, basicMaximum * factor / 4u);
        requested.directional = std::max(directionalFloor, directionalMaximum * factor / 4u);
        return requested;
    }
    void observe(std::uint32_t casts) noexcept {
        if (casts >= 320) {
            lowStreak_ = 0;
            if (++highStreak_ >= 2) {
                if (level_ < 2) ++level_;
                highStreak_ = 0;
            }
        } else if (casts < 230) {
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
