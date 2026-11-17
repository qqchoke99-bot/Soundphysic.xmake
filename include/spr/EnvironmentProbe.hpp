#pragma once

// Environment probe: the input SPZR needs from whatever can see the world.
//
// WHY THIS EXISTS
//
// SPZR's own raycast has never executed on device. The measurement is gated on
// BedrockBlockWorld::available(), which requires a byte-signature match for the
// engine's solid-block predicate, and on 1.26.52 that signature does not resolve
// (BlockSolid = 0x0). Because that also returns before the frame hook is installed,
// the whole acoustic path dies with one missing address. Four releases of tuning were
// spent on a measurement that could not run.
//
// Rather than keep hunting one signature, this header inverts the dependency: SPZR
// accepts a small, explicit description of the space it is in, from any source that
// can produce one - our own raycast once it works, a host-side helper, a hand-written
// test, or a debug command. SPZR then turns it into EFX parameters.
//
// The measurement is deliberately expressed in physical terms (volume, surface area,
// absorption, free path) rather than in EFX parameters. That keeps the physics here
// and the engine mapping in one place, and it means a better world reader later does
// not require touching the reverb code.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

// A complete estimate of the space around the listener.
//
// All lengths are in metres, which is what Bedrock block units are at the default
// distanceFactor. If a producer works in different units it must convert before
// filling this in; nothing downstream rescales.
struct EnvironmentProbe {
    // True when the producer actually measured something. A probe with
    // valid == false must leave the reverb at whatever the fail-closed path chose,
    // i.e. silent. Never invent a room.
    bool valid = false;

    // Enclosed volume of the space, cubic metres. Use the reachable air volume, not
    // the bounding box of the level: an open field is a huge box with no walls, and
    // treating that as a room is what makes outdoor reverb so obviously wrong.
    float volume = 0.0f;

    // Total boundary surface area, square metres. For an open space this is the small
    // amount of geometry that actually reflects (the ground, tree trunks) and not the
    // walls of an imaginary box - that is the whole difference between outdoors and
    // a hall.
    float surfaceArea = 0.0f;

    // Mean absorption coefficient of the boundary, 0..1.
    //   0.02 = polished stone    0.05 = smooth concrete
    //   0.10 = brick / wood floor 0.30 = carpet / vegetation
    //   0.60 = thick soft furnishing / wool
    float meanAbsorption = 0.05f;

    // How enclosed the space feels, 0..1. 0 = open sky, 1 = sealed box. This is the
    // single most useful number for deciding whether a reverb should exist at all,
    // and it is cheaper to estimate than volume or surface area (it is just the
    // fraction of probe rays that hit anything).
    float enclosure = 0.0f;

    // Fraction of upward-facing probe rays that escape without hitting a roof.
    // This distinguishes open terrain from a roofed cave even when both have low
    // overall enclosure due to a large entrance.
    float openSky = 0.0f;

    // Mean straight-line distance a ray travels before hitting geometry, metres.
    // Small = cramped. This correlates strongly with perceived room size, and unlike
    // volume it is cheap to measure from a handful of rays.
    float meanFreePath = 0.0f;

    // Optional room size hint in metres, if the producer knows it directly. Zero
    // means "derive from volume and surface area".
    float characteristicSize = 0.0f;

    // Optional: mean reflectivity of the boundary materials relative to stone, in the
    // units SPR's upstream config uses (stone 1.5, wood 0.4, wool 0.1). Zero means
    // "derive from meanAbsorption". Kept because SPZR's own raycast already produces
    // it in bounceReflectivity[], and mixing the two scales would be worse than
    // accepting both.
    float meanReflectivity = 0.0f;

    // Whether the listener is submerged. Independent of the room shape; it selects a
    // different filter and a much shorter, dead reverb.
    bool listenerUnderwater = false;
};

// Conservative sanity limits. A probe outside these bounds is treated as invalid
// rather than clamped into something plausible: a wild value means the producer is
// broken, and a broken producer must not silently shape the audio.
inline bool probeIsSane(const EnvironmentProbe& p) noexcept {
    if (!p.valid) return false;
    const auto finite = [](float v) { return std::isfinite(v); };
    if (!finite(p.volume) || !finite(p.surfaceArea) || !finite(p.meanAbsorption) ||
        !finite(p.enclosure) || !finite(p.openSky) || !finite(p.meanFreePath) || !finite(p.characteristicSize) ||
        !finite(p.meanReflectivity))
        return false;
    if (p.volume < 0.0f || p.surfaceArea < 0.0f) return false;
    // A cubic kilometre of enclosed air is 1e9 m^3. Past that the number is not a room.
    if (p.volume > 1.0e9f || p.surfaceArea > 1.0e8f) return false;
    if (p.meanAbsorption < 0.0f || p.meanAbsorption > 1.0f) return false;
    if (p.enclosure < 0.0f || p.enclosure > 1.0f) return false;
    if (p.openSky < 0.0f || p.openSky > 1.0f) return false;
    if (p.meanFreePath < 0.0f || p.meanFreePath > 2000.0f) return false;
    if (p.characteristicSize < 0.0f || p.characteristicSize > 2000.0f) return false;
    if (p.meanReflectivity < 0.0f || p.meanReflectivity > 4.0f) return false;
    return true;
}

// Resound-style open-terrain gate: a clear sky alone is not enough (a canyon can
// have one), and low enclosure alone is not enough (a large roofed cavern can).
// Both measurements must indicate open terrain before sends are driven to zero.
inline bool isOpenTerrain(const EnvironmentProbe& p) noexcept {
    return probeIsSane(p) && p.openSky >= 0.75f && p.enclosure < 0.60f;
}

// Maximum supported reverberation decay time (T60) across the room evaluators and
// the vendored OpenAL Soft EAX reverb FDN (keeps FDN poles strictly inside the unit
// circle in float32 while allowing massive subterranean caverns and halls to sustain
// full 30-second natural decay tails).
inline constexpr float kMaxReverbDecaySeconds = 30.0f;

// Sabine reverberation time, T60 = 0.161 * V / (S * alpha).
//
// This is the equation the whole feature hangs on: a big hard room rings, a small soft
// one does not. The engine accepts any decay in 0.1..30 s, so the job is to compute it
// honestly and let the room decide rather than picking a constant.
//
// Returns 0 when the geometry cannot support a tail (no volume, no surfaces, fully
// absorbing) so the caller can distinguish "no room" from "a very short room".
inline float sabineDecaySeconds(const EnvironmentProbe& p) noexcept {
    if (!probeIsSane(p)) return 0.0f;
    if (p.volume <= 0.0f || p.surfaceArea <= 0.0f) return 0.0f;

    // Sabine breaks down as absorption approaches 1; the effective absorption is
    // floored so a fully padded room gives a short tail instead of a division blow-up.
    const float alpha = std::clamp(p.meanAbsorption, 0.01f, 0.99f);
    float t60 = 0.161f * p.volume / (p.surfaceArea * alpha);

    // Enclosure gates the result. Sabine assumes a closed volume; an open space has no
    // volume to speak of and the formula over-reports wildly. Fading the tail out as
    // enclosure drops is the difference between "outside is silent" and "outside sounds
    // like a cathedral made of air", which is the single most obvious failure of a
    // naive reverb.
    const float openness = std::clamp(p.enclosure, 0.0f, 1.0f);
    t60 *= openness * openness;

    // Underwater: the water surface is a near-perfect reflector but the medium kills
    // high frequencies fast, so the audible tail collapses. Modelled as a hard cap.
    if (p.listenerUnderwater) t60 = std::min(t60, 0.35f);

    return std::clamp(t60, 0.0f, kMaxReverbDecaySeconds);
}

// Characteristic room dimension in metres, used to drive EFX density (which is a
// room-SIZE control in OpenAL Soft, not a "how thick" control).
//
// OpenAL Soft derives delay-line length from density as
//     length_mult = max(1, cbrt(density * 1000))
// so density 0.001 gives ~x1 and density 1.0 gives ~x10, spanning roughly 5..50 m of
// effective room. Inverting that gives a direct size mapping instead of a magic 0.5.
inline float characteristicSizeFor(const EnvironmentProbe& p) noexcept {
    if (!probeIsSane(p)) return 0.0f;
    if (p.characteristicSize > 0.0f) return p.characteristicSize;
    if (p.volume <= 0.0f || p.surfaceArea <= 0.0f) return 0.0f;
    // V/S is a standard mean-length scale for a volume; 6V/S is the mean free path of
    // a diffuse field, which for a cube equals the edge length.
    return 6.0f * p.volume / p.surfaceArea;
}

inline float densityForSize(float metres) noexcept {
    if (!(metres > 0.0f)) return 0.0f;
    // Inverse of length_mult = cbrt(density*1000), with length_mult capped at 10.
    const float lengthMult = std::clamp(metres / 5.0f, 1.0f, 10.0f);
    const float density = (lengthMult * lengthMult * lengthMult) / 1000.0f;
    return std::clamp(density, 0.0f, 1.0f);
}

} // namespace sprbedrock::spr
