// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/AcousticEvaluator.hpp"
#include <cmath>
namespace sprbedrock::spr {
// Optional source/listener measurement freshness guard for M5. No physics is
// inferred from cached data after movement, world change, or clock rollback.
struct ReflectionMotionGuard {
    Vec3 source{}, listener{};
    double capturedAt = 0;
    std::uint64_t epoch = 0;
    bool valid = false;
    bool current(Vec3 s, Vec3 l, double now, std::uint64_t currentEpoch) const noexcept {
        auto finite = [](Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); };
        return valid && epoch != 0 && epoch == currentEpoch && finite(source) && finite(listener) &&
            finite(s) && finite(l) && std::isfinite(capturedAt) && std::isfinite(now) &&
            now >= capturedAt && now - capturedAt <= 0.15 &&
            (s - source).lengthSquared() < 0.09 && (l - listener).lengthSquared() < 0.09;
    }
};
}
