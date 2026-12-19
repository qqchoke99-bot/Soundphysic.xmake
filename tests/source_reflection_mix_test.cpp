// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "spr/SourceReflectionMix.hpp"
#include "spr/WetOcclusion.hpp"
#include <cmath>
#include <limits>
using namespace sprbedrock::spr;
int main() {
    AcousticResult room{}; room.evaluated = true;
    room.sendGain = {0.8f,0.6f,0.4f,0.2f}; room.echoSendGain = 0.5f;
    SourceReflectionPaths p{};
    auto unchanged = applySourceReflectionMix(room, p);
    bool ok = unchanged.sendGain == room.sendGain && unchanged.echoSendGain == room.echoSendGain;
    p.earlyCount = 1; p.earlyWeight = 0.1f; p.earlyExcessMeters = 3.43;
    p.lateCount = 1; p.lateWeight = 0.4f;
    auto r = applySourceReflectionMix(room, p);
    for (unsigned i=0;i<4;i++) ok = ok && r.sendGain[i] >= 0 && r.sendGain[i] <= room.sendGain[i];
    ok = ok && r.echoSendGain >= 0 && r.echoSendGain <= room.echoSendGain &&
         r.rtEarlySendGain > 0 && r.rtEarlySendGain <= room.sendGain[0] &&
         std::abs(r.rtEarlyDelaySeconds - 0.01f) < 1e-5f;
    SourceReflectionPaths lateOnly{};
    lateOnly.lateCount = 1; lateOnly.lateWeight = 0.0f;
    const auto lateResult = applySourceReflectionMix(room, lateOnly);
    ok = ok && lateResult.sendGain == room.sendGain && lateResult.echoSendGain < room.echoSendGain;
    auto blocked = applySourceReflectionMix(occludeWetSends(room,0,0),p);
    ok = ok && blocked.sendGain[0] == 0 && blocked.echoSendGain == 0 && blocked.rtEarlySendGain == 0;
    p.earlyWeight = std::numeric_limits<float>::quiet_NaN();
    ok = ok && applySourceReflectionMix(room,p).sendGain == room.sendGain;
    return ok ? 0 : 1;
}
