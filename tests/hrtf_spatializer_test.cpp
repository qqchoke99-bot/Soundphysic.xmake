#include "audio/HrtfSpatializer.hpp"

#include <cassert>
#include <cmath>
#include <limits>

using sprbedrock::audio::FmodListenerPose;
using sprbedrock::audio::hrtf::RelativePosition;
using sprbedrock::audio::hrtf::toListenerSpace;

namespace {
bool near(float a, float b) { return std::abs(a - b) < 1.0e-5f; }
}

int main() {
    FmodListenerPose listener{};
    listener.hasOrientation = true;
    listener.forwardX = 0.0f;
    listener.forwardY = 0.0f;
    listener.forwardZ = 1.0f;
    listener.upX = 0.0f;
    listener.upY = 1.0f;
    listener.upZ = 0.0f;

    RelativePosition relative{};
    assert(toListenerSpace(listener, 4.0f, 2.0f, 10.0f, relative));
    assert(near(relative.x, 4.0f));
    assert(near(relative.y, 2.0f));
    assert(near(relative.z, -10.0f));

    listener.x = 4.0f;
    listener.y = 2.0f;
    listener.z = 10.0f;
    assert(toListenerSpace(listener, 4.0f, 2.0f, 10.0f, relative));
    assert(near(relative.x, 0.0f) && near(relative.y, 0.0f) && near(relative.z, 0.0f));

    // A quarter-turn around world-up: world +X is now listener-forward (-Z).
    listener.x = listener.y = listener.z = 0.0f;
    listener.forwardX = 1.0f;
    listener.forwardY = 0.0f;
    listener.forwardZ = 0.0f;
    listener.upX = 0.0f;
    listener.upY = 1.0f;
    listener.upZ = 0.0f;
    assert(toListenerSpace(listener, 3.0f, 0.0f, 0.0f, relative));
    assert(near(relative.x, 0.0f) && near(relative.y, 0.0f) && near(relative.z, -3.0f));

    listener.hasOrientation = false;
    assert(!toListenerSpace(listener, 1.0f, 0.0f, 0.0f, relative));
    listener.hasOrientation = true;
    assert(!toListenerSpace(listener, std::numeric_limits<float>::infinity(),
                            0.0f, 0.0f, relative));
    return 0;
}
