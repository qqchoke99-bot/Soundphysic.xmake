#include "spr/RoomModes.hpp"

#include <cassert>
#include <cmath>

using namespace sprbedrock::spr;

int main() {
    // Textbook modal room: 5 m characteristic size, stone-hard boundaries,
    // nearly fully enclosed, a real tail. Must be strongly on.
    const float strong = computeModeBoost(5.0f, 0.10f, 0.90f, 1.0f);
    assert(strong > 0.6f && strong <= 1.0f);

    // Every missing precondition zeroes the boost (product form):
    // a cavern is too big for audible modes...
    assert(computeModeBoost(60.0f, 0.15f, 0.95f, 8.0f) == 0.0f);
    // ...an open-sided shelter has no resonant cavity...
    assert(computeModeBoost(6.0f, 0.15f, 0.25f, 0.5f) < 0.1f);
    // ...soft boundaries absorb the resonances away...
    assert(computeModeBoost(5.0f, 0.45f, 0.90f, 1.0f) < 0.1f);
    // ...and a room with no tail has nothing to resonate.
    assert(computeModeBoost(5.0f, 0.10f, 0.90f, 0.05f) < 0.1f);

    // Monotonic in size: a 4 m room is fully modal, a 12 m room is not.
    const float tiny = computeModeBoost(4.0f, 0.05f, 0.95f, 1.0f);
    const float medium = computeModeBoost(12.0f, 0.05f, 0.95f, 1.0f);
    assert(tiny > medium && tiny > 0.9f && medium < 0.2f);

    // Fail closed on bad geometry / non-finite input.
    assert(computeModeBoost(0.0f, 0.10f, 0.90f, 1.0f) == 0.0f);
    assert(computeModeBoost(-3.0f, 0.10f, 0.90f, 1.0f) == 0.0f);
    assert(computeModeBoost(std::nan(""), 0.10f, 0.90f, 1.0f) == 0.0f);
    assert(computeModeBoost(5.0f, std::nan(""), 0.90f, 1.0f) == 0.0f);
    assert(computeModeBoost(5.0f, 0.10f, std::nan(""), 1.0f) == 0.0f);
    assert(computeModeBoost(5.0f, 0.10f, 0.90f, std::nan("")) == 0.0f);
    return 0;
}
