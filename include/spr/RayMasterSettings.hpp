#pragma once

#include <algorithm>
#include <cstdint>

namespace sprbedrock::spr {

enum class RayPreset : unsigned { Default = 0, Custom = 1, High = 2 };

struct RayCounts {
    unsigned basic = 32;
    unsigned directional = 90;
    unsigned primary = 24;
    unsigned occlusion = 20;
};

inline RayCounts clampRayCounts(RayCounts counts) noexcept {
    counts.basic = std::clamp(counts.basic, 8u, 200u);
    counts.directional = std::clamp(counts.directional, 90u, 200u);
    counts.primary = std::clamp(counts.primary, 8u, 32u);
    counts.occlusion = std::clamp(counts.occlusion, 1u, 32u);
    return counts;
}

inline RayCounts rayCountsForPreset(RayPreset preset, RayCounts custom) noexcept {
    if (preset == RayPreset::High) return {200, 200, 32, 32};
    if (preset == RayPreset::Custom) return clampRayCounts(custom);
    return {};
}

} // namespace sprbedrock::spr
