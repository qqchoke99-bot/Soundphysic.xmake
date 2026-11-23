// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/BlockMaterials.hpp"
#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {
// BlockMaterials::absorption is an occlusion multiplier, not a surface Sabine
// coefficient. Use the same reflectivity-to-absorption mapping as the room probe.
inline double directionalReflectionRetention(MaterialAcoustics surface) noexcept {
    if (!std::isfinite(surface.reflectivity) || surface.fluid) return 0.0;
    const double r = std::clamp(static_cast<double>(surface.reflectivity), 0.0, 4.0);
    if (r <= 0.0) return 0.0;
    const double alpha = std::clamp(0.80 * std::exp(-1.90 * std::clamp(r, 0.02, 4.0)), 0.02, 0.90);
    return std::clamp((r / 1.5) * (1.0 - alpha), 0.0, 1.0);
}
} // namespace sprbedrock::spr
