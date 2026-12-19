#include "spr/SppSeparateReverb.hpp"
#include <cassert>
#include <cmath>
#include <limits>
using namespace sprbedrock::spr;
int main() {
    SppRoomMeasurement room{};
    assert(!makeSppSeparateReverb(room).valid);
    room.valid = true;
    room.visibleReturns = 8;
    room.earlyVisibility = 0.8f;
    room.lateVisibility = 0.5f;
    room.meanEarlyArrivalMeters = 6.86f;
    room.meanLateArrivalMeters = 27.44f;
    room.decaySeconds = 2.0f;
    const auto layer = makeSppSeparateReverb(room);
    assert(layer.valid && std::abs(layer.earlyDelaySeconds - 0.02f) < 0.0001f);
    assert(std::abs(layer.lateDelaySeconds - 0.06f) < 0.0001f);
    assert(layer.earlyGain <= 0.15f && layer.lateGain <= 0.15f);
    assert(!gateSppSeparateReverb(layer, false, true, 1.0f).valid);
    assert(!gateSppSeparateReverb(layer, true, false, 1.0f).valid);
    assert(!gateSppSeparateReverb(layer, true, true, 0.0f).valid);
    assert(!gateSppSeparateReverb(layer, true, true,
                                  std::numeric_limits<float>::quiet_NaN()).valid);
    const auto attenuated = gateSppSeparateReverb(layer, true, true, 0.2f);
    assert(attenuated.valid && std::abs(attenuated.earlyGain - layer.earlyGain * 0.2f) < 1e-6f);
    room.meanLateArrivalMeters = std::numeric_limits<float>::quiet_NaN();
    assert(!makeSppSeparateReverb(room).valid);
    room.meanLateArrivalMeters = 0.0f;
    room.visibleReturns = 0;
    assert(!makeSppSeparateReverb(room).valid);
}
