// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Source-only; not run.
#include "spr/ReflectionMotionGuard.hpp"
#include <limits>
using namespace sprbedrock::spr;
int main() {
    ReflectionMotionGuard g; g.valid = true; g.epoch = 5; g.capturedAt = 10;
    bool ok = g.current({}, {}, 10.1, 5) && !g.current({1,0,0}, {}, 10.1, 5) &&
        !g.current({}, {0,0,1}, 10.1, 5) && !g.current({}, {}, 10.2, 5) &&
        !g.current({}, {}, 9.9, 5) && !g.current({}, {}, 10.1, 6) &&
        !g.current({std::numeric_limits<double>::quiet_NaN(),0,0}, {}, 10.1, 5);
    return ok ? 0 : 1;
}
