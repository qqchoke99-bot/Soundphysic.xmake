// Pins the environment -> reverb mapping.
//
// The reverb has been flat for every release for two separate reasons: the presets were
// configured once from a default-constructed config, and the decay never came from the
// room. The first half is fixed by plumbing EnvironmentProbe through; this test pins the
// second half - that realistic rooms produce audibly different decay times, in the right
// order, and that nothing wild escapes into the engine.
//
// The cases below are chosen so the expected ORDERING is physically uncontroversial.
// Exact values are Sabine estimates and will differ from any particular room; the test
// asserts the relationships that a listener would notice.

#include <cstdio>

#include "spr/EnvironmentProbe.hpp"

using sprbedrock::spr::EnvironmentProbe;
using sprbedrock::spr::characteristicSizeFor;
namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[probe] FAILED: %s\n", what);
        ++failures;
    }
}

void expectBetween(float value, float lo, float hi, const char* what) {
    if (!(value >= lo && value <= hi)) {
        std::fprintf(stderr, "[probe] FAILED: %s (got %.3f, want %.3f..%.3f)\n", what, value,
                     lo, hi);
        ++failures;
    }
}

// A closet: 2x2x2 m, 24 m^2 of painted drywall (alpha 0.05).
EnvironmentProbe closet() {
    EnvironmentProbe p;
    p.valid = true;
    p.volume = 2.0f * 2.0f * 2.0f;   // 8 m^3
    p.surfaceArea = 6.0f * 4.0f;     // 24 m^2
    p.meanAbsorption = 0.05f;
    p.enclosure = 1.0f;
    p.meanFreePath = 1.0f;
    return p;
}

// A stone hall: 20x10x10 m, hard bare rock (alpha 0.02).
EnvironmentProbe stoneHall() {
    EnvironmentProbe p;
    p.valid = true;
    p.volume = 2000.0f;
    p.surfaceArea = 2.0f * (400.0f + 200.0f + 200.0f);  // 1600 m^2
    p.meanAbsorption = 0.02f;
    p.enclosure = 0.95f;
    p.meanFreePath = 8.0f;
    return p;
}

// A carpeted room: same volume as the closet but soft surfaces.
EnvironmentProbe softRoom() {
    EnvironmentProbe p = closet();
    p.meanAbsorption = 0.60f;
    return p;
}

// Outdoors: effectively no enclosed volume, small reflecting geometry, no limit.
EnvironmentProbe openField() {
    EnvironmentProbe p;
    p.valid = true;
    p.volume = 50.0f;      // the sliver of air above the ground, not a room
    p.surfaceArea = 900.0f;  // ground, trunks, foliage
    p.meanAbsorption = 0.35f;
    p.enclosure = 0.0f;      // rays mostly escape
    p.openSky = 1.0f;
    p.meanFreePath = 40.0f;
    return p;
}

}  // namespace

int main() {
    const float tCloset = sprbedrock::spr::sabineDecaySeconds(closet());
    const float tHall = sprbedrock::spr::sabineDecaySeconds(stoneHall());
    const float tSoft = sprbedrock::spr::sabineDecaySeconds(softRoom());
    const float tField = sprbedrock::spr::sabineDecaySeconds(openField());

    std::printf("[probe] closet=%.2fs softRoom=%.2fs stoneHall=%.2fs openField=%.2fs\n",
                tCloset, tSoft, tHall, tField);

    // A big hard room must ring longer than a small hard one. This is the ordering the
    // whole feature exists to express; if it ever inverts, the reverb is lying.
    expect(tHall > tCloset, "a stone hall must decay longer than a closet");
    expect(tHall > 2.0f, "a 20x10x10 stone hall should ring for well over 2 seconds");

    // Absorption must shorten the tail, all else equal.
    expect(tSoft < tCloset, "a carpeted room must decay faster than a bare one");
    expect(tSoft > 0.0f, "even a soft room has some tail");

    // Outdoors must be effectively dry. This is the case the naive Sabine formula gets
    // spectacularly wrong, because a huge box of air with hard walls rings for minutes.
    expect(tField < 0.15f, "an open field must not produce an audible tail");
    expect(sprbedrock::spr::isOpenTerrain(openField()),
           "open sky plus low enclosure must trigger the dry-send gate");
    EnvironmentProbe roofed = openField();
    roofed.openSky = 0.10f;
    expect(!sprbedrock::spr::isOpenTerrain(roofed),
           "a roofed cavern must not trigger the open-terrain gate");
    EnvironmentProbe canyon = openField();
    canyon.enclosure = 0.65f;
    expect(!sprbedrock::spr::isOpenTerrain(canyon),
           "a high-enclosure canyon must not trigger the open-terrain gate");

    // Nothing may leave the range the engine accepts (0..30 s), or apply will be rejected
    // with AL_INVALID_VALUE and the room silently keeps its previous value.
    EnvironmentProbe colossalCavern;
    colossalCavern.valid = true;
    colossalCavern.volume = 3.5e6f;       // ~170x170x120 m subterranean cathedral
    colossalCavern.surfaceArea = 1.4e5f;
    colossalCavern.meanAbsorption = 0.05f;
    colossalCavern.enclosure = 0.98f;
    colossalCavern.openSky = 0.0f;
    const float tColossal = sprbedrock::spr::sabineDecaySeconds(colossalCavern);
    expect(tColossal > 25.0f && tColossal <= sprbedrock::spr::kMaxReverbDecaySeconds,
           "colossal sealed stone cavern sustains full 25..30 s Sabine decay");
    for (float t : {tCloset, tSoft, tHall, tField, tColossal})
        expectBetween(t, 0.0f, sprbedrock::spr::kMaxReverbDecaySeconds,
                      "decay must stay inside the engine's accepted 0..30 s range");

    // An invalid probe must produce no room at all, never a default one.
    EnvironmentProbe bad;
    bad.valid = false;
    expect(sprbedrock::spr::sabineDecaySeconds(bad) == 0.0f,
           "an unmeasured space must produce no reverb, not a default");

    // Insane values are rejected rather than clamped into looking plausible.
    EnvironmentProbe insane = closet();
    insane.surfaceArea = 0.0f;
    expect(sprbedrock::spr::sabineDecaySeconds(insane) == 0.0f,
           "a probe with no surface area must not produce a tail");

    // Density follows size, since OpenAL Soft uses density as a room-size control.
    const float sizeCloset = characteristicSizeFor(closet());
    const float sizeHall = characteristicSizeFor(stoneHall());
    expect(sizeHall > sizeCloset, "the hall must be larger than the closet");
    expectBetween(sprbedrock::spr::densityForSize(sizeCloset), 0.0f, 1.0f,
                  "density must stay in the engine's range");
    expect(sprbedrock::spr::densityForSize(sizeHall) >
               sprbedrock::spr::densityForSize(sizeCloset),
           "a bigger room must map to a higher density");

    if (failures == 0) std::printf("[probe] environment -> reverb mapping behaves\n");
    return failures == 0 ? 0 : 1;
}
