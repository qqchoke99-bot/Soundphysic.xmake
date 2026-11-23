#include "spr/AdaptiveRayBudget.hpp"

#include <cstdio>

int main() {
    using namespace sprbedrock::spr;
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
    };
    AdaptiveRayBudget budget;
    const RayCounts requested{200, 200, 32, 32};
    const auto initial = budget.apply(requested);
    check(initial.basic == 100 && initial.directional == 150, "initial limits");
    budget.observe(400);
    check(budget.level() == 0, "one costly sample does not change quality");
    budget.observe(400);
    const auto reduced = budget.apply(requested);
    check(budget.level() == 1 && reduced.basic < initial.basic &&
          reduced.directional < initial.directional, "sustained cost reduces work");
    budget.observe(400); budget.observe(400);
    const auto further = budget.apply(requested);
    check(budget.level() == 2 && further.basic < reduced.basic &&
          further.directional >= 90, "work reduction stays bounded");
    for (int i = 0; i < 5; ++i) budget.observe(200);
    check(budget.level() == 2, "one cheap run does not immediately restore quality");
    budget.observe(200);
    check(budget.level() == 1, "quality recovers gradually");
    const auto small = budget.apply({8, 90, 8, 1});
    check(small.basic <= 8 && small.directional <= 90 && small.primary <= 8 &&
          small.occlusion == 1, "adaptive sampling never exceeds requested maxima");
    budget.reset();
    check(budget.level() == 0, "reset clears adaptive history");
    for (int i = 0; i < 50; ++i) budget.observe(200);
    const auto stable = budget.apply(requested);
    check(stable.basic == 100 && stable.directional == 150,
          "cheap measurements never boost above stability limits");
    std::printf("Adaptive ray budget: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
