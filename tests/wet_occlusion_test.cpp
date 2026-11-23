#include "spr/WetOcclusion.hpp"
#include <cmath>
#include <cstdio>
#include <limits>
int main() {
    using namespace sprbedrock::spr;
    AcousticResult room{};
    room.sendGain = {0.8f, 0.6f, 0.4f, 0.2f};
    room.sendCutoff = {1.0f, 0.8f, 0.6f, 0.4f};
    room.echoSendGain = 0.5f;
    const auto clear = occludeWetSends(room, 1.0f, 1.0f);
    const auto wall = occludeWetSends(room, 0.1f, 0.2f);
    const auto muted = occludeWetSends(room, 0.0f, 0.5f);
    const auto bad = occludeWetSends(room, std::numeric_limits<float>::quiet_NaN(), 1.0f);
    const bool ok = clear.sendGain == room.sendGain && clear.sendCutoff == room.sendCutoff &&
        clear.echoSendGain == room.echoSendGain &&
        std::abs(wall.sendGain[0] - 0.08f) < 0.00001f &&
        std::abs(wall.sendCutoff[0] - 0.2f) < 0.00001f &&
        std::abs(wall.echoSendGain - 0.05f) < 0.00001f &&
        muted.sendGain[0] == 0.0f && muted.echoSendGain == 0.0f && bad.sendGain[0] == 0.0f;
    std::printf("wet occlusion: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
