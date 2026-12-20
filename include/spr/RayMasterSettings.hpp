#pragma once

#include <algorithm>
#include <cstdint>

namespace sprbedrock::spr {

enum class RayPreset : unsigned { Default = 0, Custom = 1, High = 2 };

// User-directed caps (26.62 perf round): basic and directional both live in
// [32, 68]; primary and occlusion keep their original [8, 32] / [1, 32].
struct RayCounts {
    unsigned basic = 32;
    unsigned directional = 68;
    unsigned primary = 24;
    unsigned occlusion = 20;
};

inline RayCounts clampRayCounts(RayCounts counts) noexcept {
    counts.basic = std::clamp(counts.basic, 32u, 68u);
    counts.directional = std::clamp(counts.directional, 32u, 68u);
    counts.primary = std::clamp(counts.primary, 8u, 32u);
    counts.occlusion = std::clamp(counts.occlusion, 1u, 32u);
    return counts;
}

inline RayCounts rayCountsForPreset(RayPreset preset, RayCounts custom) noexcept {
    if (preset == RayPreset::High) return {68, 68, 32, 32};
    if (preset == RayPreset::Custom) return clampRayCounts(custom);
    return {};
}

} // namespace sprbedrock::spr
