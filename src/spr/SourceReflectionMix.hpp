// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/AcousticEvaluator.hpp"
#include "spr/SourceReflectionPaths.hpp"
#include <algorithm>
#include <cmath>
namespace sprbedrock::spr {
// Modulates an already-authorized room send, never raises it. A missing sample
// keeps the existing mix unchanged; this cannot authorize a reflection or
// establish an opening. EFX's reverb slot is shared, so these are source-level
// send adjustments, not independent source-specific delays or EFX slots.
inline AcousticResult applySourceReflectionMix(AcousticResult room,
                                                const SourceReflectionPaths& paths) noexcept {
    if (!room.evaluated || paths.earlyCount == 0 || !std::isfinite(paths.earlyWeight)) return room;
    const float early = std::clamp(paths.earlyWeight, 0.0f, 1.0f);
    const float reverbScale = 0.75f + 0.25f * early;
    for (auto& gain : room.sendGain)
        gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) * reverbScale : 0.0f;
    // Late measurements can only reduce the separately authorized echo send.
    if (paths.lateCount && std::isfinite(paths.lateWeight)) {
        const float late = std::clamp(paths.lateWeight, 0.0f, 1.0f);
        room.echoSendGain = std::isfinite(room.echoSendGain)
            ? std::clamp(room.echoSendGain, 0.0f, 1.0f) * (0.75f + 0.25f * late) : 0.0f;
    }
    return room;
}
}
