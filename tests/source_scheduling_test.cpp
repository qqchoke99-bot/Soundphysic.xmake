// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Host test for the SourceRayBudget priority order: initial evaluation,
// bounded deferral fairness, useful openings, audibility (distance), and
// the deterministic index tie-break.
#include "spr/SourceScheduling.hpp"

#include <cstdio>

using namespace sprbedrock::spr;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
    };

    // A source that has never been evaluated outranks a nearer one.
    {
        SourceScheduleItem items[] = {
            {0, false, false, 0, 5.0},
            {1, true, false, 0, 40.0},
        };
        prioritizeSources(items, items + 2);
        check(items[0].index == 1, "needsInitialEval outranks distance");
    }

    // Bounded deferral fairness: a starved source jumps the queue even when
    // it is farther away, so a dense scene cannot starve it forever.
    {
        SourceScheduleItem items[] = {
            {0, false, false, 0, 5.0},
            {1, false, false, 2, 40.0},
        };
        prioritizeSources(items, items + 2);
        check(items[0].index == 1, "deferrals outrank distance");
    }

    // A known useful opening beats a plain nearer source at equal deferrals.
    {
        SourceScheduleItem items[] = {
            {0, false, false, 0, 5.0},
            {1, false, true, 0, 30.0},
        };
        prioritizeSources(items, items + 2);
        check(items[0].index == 1, "usefulOpening outranks distance");
    }

    // Nearest first when higher-priority signals tie — the audibility proxy.
    {
        SourceScheduleItem items[] = {
            {0, false, false, 0, 30.0},
            {1, false, false, 0, 5.0},
            {2, false, false, 0, 15.0},
        };
        prioritizeSources(items, items + 3);
        check(items[0].index == 1 && items[1].index == 2 && items[2].index == 0,
              "distance orders nearest first");
    }

    // Deterministic tie-break on index for identical priorities.
    {
        SourceScheduleItem items[] = {
            {2, false, false, 0, 10.0},
            {0, false, false, 0, 10.0},
            {1, false, false, 0, 10.0},
        };
        prioritizeSources(items, items + 3);
        check(items[0].index == 0 && items[1].index == 1 && items[2].index == 2,
              "index breaks full ties deterministically");
    }

    // Full pipeline: initial > deferred > opening > distance > index.
    {
        SourceScheduleItem items[] = {
            {0, false, false, 0, 1.0},   // nearest but plain
            {1, false, true, 0, 50.0},  // opening, far
            {2, true, false, 0, 99.0},  // never evaluated, farthest
            {3, false, false, 1, 60.0}, // deferred once, farthest plain
            {4, false, false, 0, 2.0},  // second nearest
        };
        prioritizeSources(items, items + 5);
        check(items[0].index == 2, "1: never-evaluated first");
        check(items[1].index == 3, "2: deferred source promoted");
        check(items[2].index == 1, "3: useful opening before plain distance");
        check(items[3].index == 0 && items[4].index == 4,
              "4: nearest plain sources last, ordered by distance");
    }

    // Empty and single-element ranges must be safe.
    {
        SourceScheduleItem one[] = {{7, false, true, 3, 12.0}};
        prioritizeSources(one, one + 1);
        check(one[0].index == 7, "single item untouched");
        prioritizeSources(one, one);
    }

    if (failures == 0) std::printf("source_scheduling_test: OK\n");
    return failures == 0 ? 0 : 1;
}
