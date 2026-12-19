#pragma once

// Room-mode (standing-wave) boost for small hard enclosures.
//
// WHY THIS EXISTS
//
// Sabine's T60 assumes a diffuse field: sound energy decays uniformly in all
// directions. That assumption breaks down in small, hard rooms. Below the
// Schroeder frequency
//
//     f_s = 2000 * sqrt(T60 / V)   [Hz]
//
// the modal density is low and the room's response is dominated by a handful
// of standing waves: bass builds up at the resonant frequencies and rings
// noticeably longer than the mid-band T60. A 3x3-block Minecraft room with
// stone walls is a textbook case - f_s lands in the low hundreds of hertz,
// covering most of the musical bass range, and the walls absorb almost
// nothing down there. Listeners recognize the result instantly as a
// "boxy / boomy" small room.
//
// Our measured pipeline never renders this: one broadband T60 drives four
// parallel reverb bands whose LF decay ratios are pinned near 1.0, so a
// tiny stone room and a wool-lined one differ only in loudness, not in how
// the bass behaves.
//
// WHAT THIS COMPUTES
//
// A dimensionless 0..1 strength from the room quantities the directional
// probe already measures, mapped by the caller onto the EAX
// DECAY_LFRATIO lever (LF decay time = T60 * ratio, capped at 2.0 by the
// EFX specification). The four terms are the physical preconditions for
// audible modes:
//
//   size  - small volume pushes f_s up into the audible bass range.
//   hard  - low absorption lets the resonances ring instead of dying.
//   enc   - modes need enclosing boundaries; open-sided shelter leaks them.
//   decay - there must be a tail at all for the LF buildup to sit in.
//
// The product form matters: any missing precondition zeroes the boost, so
// open landscapes, wool rooms and caverns are all exactly untouched.

#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {

namespace detail {

// Smooth 0->1 ramp between edgeLo and edgeHi (Hermite), 0 below, 1 above.
// Non-finite input yields 0 (fail closed: no boost from bad geometry).
inline float modeRamp(float edgeLo, float edgeHi, float x) noexcept {
    if (!std::isfinite(x)) return 0.0f;
    if (!(edgeHi > edgeLo)) return x >= edgeHi ? 1.0f : 0.0f;
    const float t = std::clamp((x - edgeLo) / (edgeHi - edgeLo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

} // namespace detail

// Room-mode strength in [0, 1].
//
//   characteristicSize  metres (probe V/S characteristic size; <= 0 -> 0)
//   meanAbsorption      material absorption fraction of the boundaries
//   effectiveEnclosure  0..1 coupled enclosure (aperture escape already in)
//   decaySeconds        measured broadband T60 being published
inline float computeModeBoost(float characteristicSize, float meanAbsorption,
                              float effectiveEnclosure,
                              float decaySeconds) noexcept {
    if (!std::isfinite(characteristicSize) || !(characteristicSize > 0.0f) ||
        !std::isfinite(meanAbsorption) || !std::isfinite(effectiveEnclosure) ||
        !std::isfinite(decaySeconds)) {
        return 0.0f;
    }
    // Small rooms: falloff from 4 m (strong) to 14 m (gone). Past 14 m the
    // Schroeder frequency has dropped below the bass range and the diffuse
    // field assumption holds well enough.
    const float sizeTerm = 1.0f - detail::modeRamp(4.0f, 14.0f, characteristicSize);
    if (!(sizeTerm > 0.0f)) return 0.0f;  // halls/caverns: nothing to do
    // Hard boundaries: absorption at or below 0.10 (stone/deepslate) is full
    // strength; at or above 0.34 (wood/planks territory) modes are dead.
    const float hardTerm = 1.0f - detail::modeRamp(0.10f, 0.34f, meanAbsorption);
    // Enclosure: fully coupled spaces only; a shelter with open sides has no
    // resonant cavity.
    const float encTerm = detail::modeRamp(0.45f, 0.85f, effectiveEnclosure);
    // An audible tail to put the buildup in (a nearly anechoic small room
    // has nothing to resonate).
    const float decayTerm = detail::modeRamp(0.12f, 0.40f, decaySeconds);
    const float boost = sizeTerm * hardTerm * encTerm * decayTerm;
    return std::clamp(boost, 0.0f, 1.0f);
}

} // namespace sprbedrock::spr
