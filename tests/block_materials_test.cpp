// Pins the material tables ported from upstream SoundPhysics.
//
// The Bedrock world adapter used to answer every material question with one boolean:
// solid -> occlusion 1.0, reflectivity 0.5. Wool and stone were acoustically identical
// and water was dry. These tables are the fix, and they must stay faithful to upstream
// because they are the reason a cave sounds like a cave.

#include <cstdio>

#include "spr/BlockMaterials.hpp"

using sprbedrock::spr::MaterialAcoustics;
using sprbedrock::spr::kDefaultAbsorption;
using sprbedrock::spr::kDefaultReflectivity;
using sprbedrock::spr::materialAcoustics;
using sprbedrock::spr::blockAcoustics;
using sprbedrock::spr::doorBlockId;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[materials] FAILED: %s\n", what);
        ++failures;
    }
}

MaterialAcoustics get(const char* name) {
    MaterialAcoustics m;
    materialAcoustics(name, &m);
    return m;
}

MaterialAcoustics getBlock(const char* id) {
    MaterialAcoustics m;
    blockAcoustics(id, &m);
    return m;
}

}  // namespace

int main() {
    // Upstream's headline values. Stone is the reference at 1.5; the point of the table
    // is that a wool room and a stone room must NOT measure the same.
    expect(get("stone").reflectivity == 1.50f, "stone reflectivity is 1.5 (the reference)");
    expect(get("wool").reflectivity == 0.10f, "wool reflectivity is 0.1");
    expect(get("wood").reflectivity == 0.40f, "wood reflectivity is 0.4");
    expect(get("glass").reflectivity == 0.75f, "glass reflectivity is 0.75");
    expect(get("snow").reflectivity == 0.15f, "snow reflectivity is 0.15");

    // A 15x spread between stone and wool: this is what was being thrown away.
    expect(get("stone").reflectivity > 10.0f * get("wool").reflectivity,
           "stone must be an order of magnitude more reflective than wool");

    // Soft materials are diffuse; hard ones are not.
    expect(get("wool").diffuse, "wool is diffuse");
    expect(!get("stone").diffuse, "stone is not diffuse");

    // Non-occluding geometry. Upstream is explicit that vines and crops must not
    // silence a sound behind them; answering "solid -> 1.0 occlusion" for these is
    // exactly the bug this replaces.
    for (const char* passThrough : {"vine", "crop", "chain", "ladder", "glow_lichen",
                                    "scaffolding", "lily_pad"}) {
        const auto m = get(passThrough);
        if (m.absorption != 0.0f) {
            std::fprintf(stderr, "[materials] FAILED: %s must not occlude (absorption=%g)\n",
                         passThrough, m.absorption);
            ++failures;
        }
    }

    // Glass barely occludes but still reflects.
    expect(get("glass").absorption == 0.1f, "glass occludes at 0.1");
    expect(get("glass").reflectivity > 0.5f, "glass is still reflective");

    // Fluids are marked, and water's values are upstream's. water() in the world
    // adapter was hardcoded false, so nothing downstream could ever apply the
    // underwater filter.
    const auto water = get("water");
    expect(water.fluid, "water is flagged as a fluid");
    expect(water.absorption == 0.25f, "water occlusion is 0.25");
    expect(get("lava").fluid, "lava is flagged as a fluid");

    // BAR's block-ID lookup: exact vanilla IDs can carry their own profile, even when
    // two blocks share a sound family. Namespaced and bare vanilla identifiers agree.
    const auto stoneBlock = getBlock("minecraft:stone");
    const auto woolBlock = getBlock("wool");
    const auto glassBlock = getBlock("minecraft:glass");
    expect(stoneBlock.reflectivity == 1.50f && stoneBlock.absorption == 1.0f,
           "BAR maps stone block ID to the SPR stone profile");
    expect(woolBlock.reflectivity == 0.10f && woolBlock.absorption == 1.5f && woolBlock.diffuse,
           "BAR maps wool block ID to its independent soft profile");
    expect(glassBlock.reflectivity == 0.75f && glassBlock.absorption == 0.1f,
           "BAR maps glass block ID to its low-occlusion reflective profile");
    MaterialAcoustics grassBlock;
    const auto grassType = get("grass");
    expect(blockAcoustics("minecraft:grass_block", &grassBlock) &&
               grassBlock.reflectivity == grassType.reflectivity &&
               grassBlock.absorption == grassType.absorption &&
               grassBlock.diffuse == grassType.diffuse,
           "BAR maps grass_block to the grass sound-type profile");
    MaterialAcoustics waterBlock;
    expect(blockAcoustics("minecraft:water", &waterBlock) && waterBlock.fluid &&
               waterBlock.absorption == 0.25f,
           "BAR maps water block ID to the upstream fluid profile");
    MaterialAcoustics customNamespace;
    expect(!blockAcoustics("example:stone", &customNamespace) &&
               customNamespace.reflectivity == kDefaultReflectivity &&
               customNamespace.absorption == kDefaultAbsorption,
           "BAR does not misclassify a foreign namespace from its final path component");

    // Unknown materials fall back to upstream's defaults, not to zero and not to
    // something invented.
    MaterialAcoustics unknown;
    const bool known = materialAcoustics("definitely_not_a_block", &unknown);
    expect(!known, "an unknown material is reported as unknown");
    expect(unknown.reflectivity == kDefaultReflectivity,
           "unknown material uses upstream's default reflectivity");
    expect(unknown.absorption == kDefaultAbsorption,
           "unknown material uses upstream's default occlusion");

    // Case sensitivity: upstream keys are lowercase. A mismatch must be visible as
    // "unknown" rather than silently matching the wrong row.
    MaterialAcoustics upper;
    expect(!materialAcoustics("STONE", &upper), "lookup is exact, not case-folded");

    // Doors are non-solid voxels: the occlusion ray gates their seal profile
    // on this id check, so vanilla doors/trapdoors must match while foreign
    // namespaces and ordinary blocks must not.
    expect(doorBlockId("minecraft:wooden_door"), "wooden_door is a door id");
    expect(doorBlockId("minecraft:iron_door"), "iron_door is a door id");
    expect(doorBlockId("minecraft:spruce_trapdoor"), "spruce_trapdoor is a door id");
    expect(!doorBlockId("example:wooden_door"),
           "foreign-namespace doors do not match the vanilla gate");
    expect(!doorBlockId("minecraft:stone"), "stone is not a door id");
    expect(!MaterialAcoustics{}.sealed,
           "profiles are not sealed unless the struck face fills the cell");

    if (failures == 0) std::printf("[materials] upstream tables ported faithfully\n");
    return failures == 0 ? 0 : 1;
}
