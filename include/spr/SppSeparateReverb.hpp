#pragma once
// Experimental, independent SPP-inspired reflection parameters. No rendering
// or authorization occurs here; the caller must gate every per-source wet path.
#include "spr/SppRoomMeasurement.hpp"
#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {

struct SppSeparateReverb {
    bool valid = false;
    float earlyGain = 0.0f;
    float lateGain = 0.0f;
    float earlyDelaySeconds = 0.0f;
    float lateDelaySeconds = 0.0f;
    float decaySeconds = 0.0f;
};

inline SppSeparateReverb makeSppSeparateReverb(const SppRoomMeasurement& room) noexcept {
    SppSeparateReverb out{};
    if (!room.valid || room.visibleReturns == 0 ||
        !std::isfinite(room.decaySeconds) || room.decaySeconds <= 0.0f ||
        !std::isfinite(room.earlyVisibility) || !std::isfinite(room.lateVisibility) ||
        !std::isfinite(room.meanEarlyArrivalMeters) || !std::isfinite(room.meanLateArrivalMeters) ||
        room.meanEarlyArrivalMeters < 0.0f || room.meanLateArrivalMeters < 0.0f) return out;
    // Kept deliberately quiet relative to the main SPR path; this is a starting
    // point, not a calibrated match to SPP. EAX late delay is relative to early.
    constexpr float soundSpeed = 343.0f;
    out.earlyGain = 0.15f * std::clamp(room.earlyVisibility, 0.0f, 1.0f);
    out.lateGain = 0.15f * std::clamp(room.lateVisibility, 0.0f, 1.0f);
    out.earlyDelaySeconds = std::clamp(room.meanEarlyArrivalMeters / soundSpeed, 0.0f, 0.3f);
    const float lateArrival = room.meanLateArrivalMeters / soundSpeed;
    out.lateDelaySeconds = std::clamp(lateArrival - out.earlyDelaySeconds, 0.0f, 0.1f);
    out.decaySeconds = std::clamp(room.decaySeconds, 0.1f, 20.0f);
    out.valid = true;
    return out;
}

} // namespace sprbedrock::spr
