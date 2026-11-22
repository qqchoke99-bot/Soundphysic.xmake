// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "audio/FmodSourceTap.hpp"

#include <cmath>

namespace sprbedrock::audio::hrtf {

struct RelativePosition {
    float x = 0.0f; // listener-right
    float y = 0.0f; // listener-up
    float z = 0.0f; // OpenAL convention: negative is in front of the listener
};

// Convert an FMOD world-space source position into OpenAL's listener-relative frame.
// FMOD provides a forward/up basis; OpenAL relative sources use +X right, +Y up, and
// -Z forward. Invalid or unavailable orientation fails closed instead of guessing.
inline bool toListenerSpace(const FmodListenerPose& listener,
                            float sourceX, float sourceY, float sourceZ,
                            RelativePosition& out) noexcept {
    if (!listener.hasOrientation || !std::isfinite(listener.x) ||
        !std::isfinite(listener.y) || !std::isfinite(listener.z) ||
        !std::isfinite(sourceX) || !std::isfinite(sourceY) ||
        !std::isfinite(sourceZ) || !std::isfinite(listener.forwardX) ||
        !std::isfinite(listener.forwardY) || !std::isfinite(listener.forwardZ) ||
        !std::isfinite(listener.upX) || !std::isfinite(listener.upY) ||
        !std::isfinite(listener.upZ)) {
        return false;
    }

    const double dx = static_cast<double>(sourceX) - listener.x;
    const double dy = static_cast<double>(sourceY) - listener.y;
    const double dz = static_cast<double>(sourceZ) - listener.z;
    // right = up x forward, matching FMOD's +Z-forward basis while OpenAL expects
    // sources in front at negative Z.
    const double rx = static_cast<double>(listener.upY) * listener.forwardZ -
                      static_cast<double>(listener.upZ) * listener.forwardY;
    const double ry = static_cast<double>(listener.upZ) * listener.forwardX -
                      static_cast<double>(listener.upX) * listener.forwardZ;
    const double rz = static_cast<double>(listener.upX) * listener.forwardY -
                      static_cast<double>(listener.upY) * listener.forwardX;
    const double x = dx * rx + dy * ry + dz * rz;
    const double y = dx * listener.upX + dy * listener.upY + dz * listener.upZ;
    const double z = -(dx * listener.forwardX + dy * listener.forwardY +
                       dz * listener.forwardZ);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        std::abs(x) > 1.0e7 || std::abs(y) > 1.0e7 || std::abs(z) > 1.0e7) {
        return false;
    }
    out = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
    return true;
}

} // namespace sprbedrock::audio::hrtf
