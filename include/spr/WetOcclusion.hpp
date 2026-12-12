#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {
// The per-source renderer receives pre-occlusion channel audio. Apply the
// already-computed direct transmission to its room sends so a blocked source
// cannot feed full-volume reverb from the listener's room.
inline AcousticResult occludeWetSends(AcousticResult room, float gain, float cutoff) noexcept {
    gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0.0f;
    cutoff = std::isfinite(cutoff) ? std::clamp(cutoff, 0.0f, 1.0f) : 0.0f;
    for (std::size_t i = 0; i < room.sendGain.size(); ++i) {
        room.sendGain[i] *= gain;
        room.sendCutoff[i] *= cutoff;
    }
    room.echoSendGain *= gain;
    room.rtEarlySendGain = std::isfinite(room.rtEarlySendGain)
        ? std::clamp(room.rtEarlySendGain, 0.0f, 1.0f) * gain : 0.0f;
    return room;
}
} // namespace sprbedrock::spr
