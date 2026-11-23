#include "spr/ReflectionMaterial.hpp"
#include <cstdio>
#include <limits>
using namespace sprbedrock::spr;
int main() {
    const double stone = directionalReflectionRetention({1.5f, 1.0f, false, false});
    const double wood = directionalReflectionRetention({0.4f, 1.0f, false, false});
    const double wool = directionalReflectionRetention({0.1f, 1.0f, true, false});
    const double fluid = directionalReflectionRetention({1.5f, 1.0f, false, true});
    const double nan = directionalReflectionRetention({std::numeric_limits<float>::quiet_NaN(), 1, false, false});
    const bool ok = stone > wood && wood > wool && wool > 0 && stone <= 1 &&
                    fluid == 0 && nan == 0 && wood * wood < wood;
    std::printf("reflection materials: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
