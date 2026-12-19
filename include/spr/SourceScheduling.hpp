// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::spr {

// Priority for spending the shared SourceRayBudget inside one update pass.
// Ordering is deliberately explicit so tests can pin it down:
//   1. sources that have never been evaluated (no valid targets yet),
//   2. sources the budget previously deferred (bounded fairness boost, so a
//      dense scene cannot starve far sources forever),
//   3. sources with a known useful opening (a corner path verified recently),
//   4. nearest source first — the best available audibility proxy,
//   5. stable index order for determinism.
// The deferral boost is capped by the caller (Slot::budgetDeferrals), so
// audibility reasserts itself once every pending source has had a turn.
struct SourceScheduleItem {
    std::size_t index = 0;      // work-array index
    bool needsInitialEval = false;
    bool usefulOpening = false; // a corner path was verified recently
    std::uint8_t deferrals = 0; // updates skipped by budget pressure
    double distance = 0.0;      // source -> listener, meters
};

inline bool sourceScheduleLess(const SourceScheduleItem& a,
                               const SourceScheduleItem& b) noexcept {
    if (a.needsInitialEval != b.needsInitialEval) return a.needsInitialEval;
    if (a.deferrals != b.deferrals) return a.deferrals > b.deferrals;
    if (a.usefulOpening != b.usefulOpening) return a.usefulOpening;
    if (a.distance != b.distance) return a.distance < b.distance;
    return a.index < b.index;
}

// Sorts [first, last) into evaluation priority order in place.
inline void prioritizeSources(SourceScheduleItem* first, SourceScheduleItem* last) noexcept {
    std::sort(first, last, sourceScheduleLess);
}

} // namespace sprbedrock::spr
