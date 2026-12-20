#pragma once

// Per-material acoustic properties, ported from upstream SoundPhysics.
//
// WHAT THIS REPLACES
//
// BedrockBlockWorld answered every material question with one boolean:
//
//     occlusion(block)    { return solidAt(block) ? 1.0f : 0.0f; }
//     reflectivity(block) { return solidAt(block) ? 0.5f : 0.0f; }
//
// which makes a wool wall and a stone wall acoustically identical, and makes water dry.
// Upstream carries two tables instead, and they are the reason a cave sounds like a
// cave. Both are reproduced here verbatim from
//   config/OcclusionConfig.java       -> absorption()
//   config/ReflectivityConfig.java    -> reflectivity()
//
// PROVENANCE AND LIMITS
//
// Upstream keys these by Minecraft Java's SoundType enum. Bedrock has no equivalent we
// can read yet (the material query is behind the same world-query work as occlusion),
// so this file exposes the TABLE and a lookup by sound-type name. When a material id
// becomes available it is mapped to a name and this table does the rest, unchanged.
// Until then callers that cannot identify a material should use the defaults, which are
// upstream's own defaults, not invented ones.
//
// Reflectivity is expressed relative to stone (stone 1.5, wood 0.4, wool 0.1) exactly
// as upstream does. It is NOT an absorption coefficient; EnvironmentRaycaster converts
// it when it needs Sabine absorption.

#include <cstddef>
#include <string_view>

namespace sprbedrock::spr {

struct MaterialAcoustics {
    // Relative reflectivity, upstream scale. 1.5 = bare stone, 0.1 = wool.
    float reflectivity = 0.5f;
    // Occlusion multiplier, upstream scale. >1 means fully blocking, 0 means the block
    // does not occlude at all (vines, crops, torches, chains).
    float absorption = 1.0f;
    // Diffuse rather than specular: soft materials scatter the return more widely.
    bool diffuse = false;
    // Fluid or fluid-like: used for the underwater filter and for skipping occlusion.
    bool fluid = false;
    // Direct-occlusion ray hits only: the struck face fully fills the cell
    // cross-section (e.g. a closed door panel), so the non-full-block leak
    // factor must not shrink this absorption. Reverb probes never set it -
    // they query through acousticsAt(), which keeps the plain profile.
    bool sealed = false;
};

// Upstream's defaults, used when a material cannot be identified.
inline constexpr float kDefaultReflectivity = 0.5f;
inline constexpr float kDefaultAbsorption = 1.0f;

namespace detail {
struct Entry {
    std::string_view name;
    MaterialAcoustics value;
};
} // namespace detail

// Reflectivity table, verbatim from ReflectivityConfig.addDefaults().
inline constexpr detail::Entry kReflectivityTable[] = {
    {"stone", {1.50f, 1.0f, false, false}},
    {"netherite_block", {1.50f, 1.0f, false, false}},
    {"tuff", {1.50f, 1.0f, false, false}},
    {"amethyst", {1.50f, 1.0f, false, false}},
    {"basalt", {1.50f, 1.0f, false, false}},
    {"calcite", {1.50f, 1.0f, false, false}},
    {"bone_block", {1.50f, 1.0f, false, false}},
    {"deepslate", {1.50f, 1.0f, false, false}},
    {"deepslate_bricks", {1.50f, 1.0f, false, false}},
    {"deepslate_tiles", {1.50f, 1.0f, false, false}},
    {"polished_deepslate", {1.50f, 1.0f, false, false}},
    {"nether_bricks", {1.50f, 1.0f, false, false}},
    {"copper", {1.25f, 1.0f, false, false}},
    {"metal", {1.25f, 1.0f, false, false}},
    {"netherrack", {1.10f, 1.0f, false, false}},
    {"nether_gold_ore", {1.10f, 1.0f, false, false}},
    {"nether_ore", {1.10f, 1.0f, false, false}},
    {"glass", {0.75f, 0.1f, false, false}},
    {"wood", {0.40f, 1.0f, false, false}},
    {"stem", {0.40f, 1.0f, false, false}},
    {"gravel", {0.30f, 1.0f, true, false}},
    {"grass", {0.30f, 1.0f, true, false}},
    {"soul_sand", {0.20f, 1.0f, true, false}},
    {"soul_soil", {0.20f, 1.0f, true, false}},
    {"coral_block", {0.20f, 1.0f, true, false}},
    {"grass_block", {0.30f, 1.0f, true, false}}, // grass sound-type profile
    {"sand", {0.20f, 1.0f, true, false}},
    {"snow", {0.15f, 0.1f, true, false}},
    {"wool", {0.10f, 1.5f, true, false}},
    {"honey_block", {0.10f, 0.5f, true, false}},
    {"moss", {0.10f, 0.75f, true, false}},
};

// Occlusion overrides, verbatim from OcclusionConfig.addDefaults(). Everything not
// listed keeps the default absorption above.
inline constexpr detail::Entry kOcclusionTable[] = {
    {"glass", {0.75f, 0.1f, false, false}},
    {"snow", {0.15f, 0.1f, true, false}},
    {"powder_snow", {0.50f, 0.1f, true, false}},
    {"bamboo", {0.50f, 0.1f, true, false}},
    {"bamboo_sapling", {0.50f, 0.1f, true, false}},
    {"wet_grass", {0.30f, 0.1f, true, false}},
    {"moss_carpet", {0.10f, 0.1f, true, false}},
    // Zero absorption: these do not occlude at all. Upstream is explicit about it,
    // because a fence post should not silence a sound behind it.
    {"weeping_vines", {0.50f, 0.0f, true, false}},
    {"twisting_vines", {0.50f, 0.0f, true, false}},
    {"vine", {0.50f, 0.0f, true, false}},
    {"sweet_berry_bush", {0.50f, 0.0f, true, false}},
    {"spore_blossom", {0.50f, 0.0f, true, false}},
    {"small_dripleaf", {0.50f, 0.0f, true, false}},
    {"roots", {0.50f, 0.0f, true, false}},
    {"pointed_dripstone", {0.50f, 0.0f, true, false}},
    {"scaffolding", {0.50f, 0.0f, true, false}},
    {"glow_lichen", {0.50f, 0.0f, true, false}},
    {"crop", {0.50f, 0.0f, true, false}},
    {"fungus", {0.50f, 0.0f, true, false}},
    {"lily_pad", {0.50f, 0.0f, true, false}},
    {"large_amethyst_bud", {1.50f, 0.0f, false, false}},
    {"medium_amethyst_bud", {1.50f, 0.0f, false, false}},
    {"small_amethyst_bud", {1.50f, 0.0f, false, false}},
    {"ladder", {0.40f, 0.0f, true, false}},
    {"chain", {1.25f, 0.0f, false, false}},
};

namespace detail {

inline bool nameEquals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) return false;
    return true;
}

template <std::size_t N>
inline bool lookup(std::string_view name, const Entry (&table)[N], MaterialAcoustics* out) noexcept {
    for (const Entry& e : table) {
        if (nameEquals(e.name, name)) {
            *out = e.value;
            return true;
        }
    }
    return false;
}

} // namespace detail

struct BlockEntry {
    std::string_view id;
    MaterialAcoustics value;
};

// BAR (Block, Absorption, Reflectivity): explicit vanilla block-ID profiles for
// upstream's block-specific defaults and common blocks with an unambiguous SPR
// sound-type mapping. Unknown IDs must not be guessed into a material category.
inline constexpr BlockEntry kBlockAcousticsTable[] = {
    {"stone", {1.50f, 1.0f, false, false}},
    {"deepslate", {1.50f, 1.0f, false, false}},
    {"tuff", {1.50f, 1.0f, false, false}},
    {"basalt", {1.50f, 1.0f, false, false}},
    {"calcite", {1.50f, 1.0f, false, false}},
    {"glass", {0.75f, 0.1f, false, false}},
    {"glass_pane", {0.75f, 0.1f, false, false}},
    {"wool", {0.10f, 1.5f, true, false}},
    {"wood", {0.40f, 1.0f, false, false}},
    {"oak_planks", {0.40f, 1.0f, false, false}},
    {"oak_log", {0.40f, 1.0f, false, false}},
    {"spruce_planks", {0.40f, 1.0f, false, false}},
    {"birch_planks", {0.40f, 1.0f, false, false}},
    {"grass_block", {0.30f, 1.0f, true, false}}, // grass sound-type profile
    {"sand", {0.20f, 1.0f, true, false}},
    {"gravel", {0.30f, 1.0f, true, false}},
    {"snow", {0.15f, 0.1f, true, false}},
    {"powder_snow", {0.50f, 0.1f, true, false}},
    {"honey_block", {0.10f, 0.5f, true, false}},
    {"moss_block", {0.10f, 0.75f, true, false}},
    {"moss_carpet", {0.10f, 0.1f, true, false}},
    {"copper_block", {1.25f, 1.0f, false, false}},
    {"netherrack", {1.10f, 1.0f, false, false}},
    {"chain", {1.25f, 0.0f, false, false}},
    {"ladder", {0.40f, 0.0f, true, false}},
    {"scaffolding", {0.50f, 0.0f, true, false}},
    {"vine", {0.50f, 0.0f, true, false}},
    {"weeping_vines", {0.50f, 0.0f, true, false}},
    {"twisting_vines", {0.50f, 0.0f, true, false}},
    {"sweet_berry_bush", {0.50f, 0.0f, true, false}},
    {"glow_lichen", {0.50f, 0.0f, true, false}},
    {"pointed_dripstone", {0.50f, 0.0f, true, false}},
    {"small_dripleaf", {0.50f, 0.0f, true, false}},
    {"spore_blossom", {0.50f, 0.0f, true, false}},
    {"lily_pad", {0.50f, 0.0f, true, false}},
    {"water", {0.75f, 0.25f, false, true}},
    {"lava", {0.50f, 0.75f, false, true}},
    {"jukebox", {0.40f, 0.0f, true, false}},
};

// Exact vanilla block-ID lookup. Accepts `stone` or `minecraft:stone`; custom
// namespaces and unknown IDs fall back to the ordinary-block defaults.
inline bool blockAcoustics(std::string_view identifier, MaterialAcoustics* out) noexcept {
    if (out == nullptr) return false;
    constexpr std::string_view vanilla = "minecraft:";
    if (identifier.starts_with(vanilla)) {
        identifier.remove_prefix(vanilla.size());
    } else if (identifier.find(':') != std::string_view::npos) {
        *out = MaterialAcoustics{kDefaultReflectivity, kDefaultAbsorption, false, false};
        return false;
    }
    for (const BlockEntry& entry : kBlockAcousticsTable) {
        if (detail::nameEquals(entry.id, identifier)) {
            *out = entry.value;
            return true;
        }
    }
    *out = MaterialAcoustics{kDefaultReflectivity, kDefaultAbsorption, false, false};
    return false;
}

// Door/trapdoor block IDs, vanilla namespace only. Doors are non-solid voxels
// with a thin collision panel: they match no BAR row, and the solid fallback
// rejects them too, so a direct-occlusion ray that hits a closed panel would
// otherwise read absorption 0 and pass sound straight through (device log:
// wooden_door -> unknown-nonsolid, absorption=0.00). Callers build the ray-hit
// seal profile from this gate; foreign namespaces keep the generic path.
inline bool doorBlockId(std::string_view identifier) noexcept {
    constexpr std::string_view vanilla = "minecraft:";
    if (identifier.starts_with(vanilla)) {
        identifier.remove_prefix(vanilla.size());
    } else if (identifier.find(':') != std::string_view::npos) {
        return false;
    }
    constexpr std::string_view doorSuffix = "_door";
    constexpr std::string_view trapdoorSuffix = "_trapdoor";
    return (identifier.size() > doorSuffix.size() &&
            identifier.ends_with(doorSuffix)) ||
           (identifier.size() > trapdoorSuffix.size() &&
            identifier.ends_with(trapdoorSuffix));
}

// Looks up a material by sound-type name (upstream's key). The reflectivity table is
// consulted first because it covers every material the occlusion table does; the
// occlusion table then overrides the occlusion factor where upstream overrides it.
//
// Returns false when the name is unknown, in which case `out` holds upstream's defaults
// and the caller should treat the block as ordinary stone-like geometry.
inline bool materialAcoustics(std::string_view name, MaterialAcoustics* out) noexcept {
    MaterialAcoustics value{};
    value.reflectivity = kDefaultReflectivity;
    value.absorption = kDefaultAbsorption;

    bool known = detail::lookup(name, kReflectivityTable, &value);

    MaterialAcoustics occlusionOverride{};
    if (detail::lookup(name, kOcclusionTable, &occlusionOverride)) {
        value.absorption = occlusionOverride.absorption;
        value.diffuse = occlusionOverride.diffuse;
        known = true;
    }

    // Fluids. Upstream keys these by block id rather than sound type, so they are
    // handled here explicitly; the values are upstream's.
    if (detail::nameEquals(name, "water")) {
        value = {0.75f, 0.25f, false, true};
        known = true;
    } else if (detail::nameEquals(name, "lava")) {
        value = {0.50f, 0.75f, false, true};
        known = true;
    } else if (detail::nameEquals(name, "jukebox")) {
        value = {0.40f, 0.0f, true, false};
        known = true;
    }

    *out = value;
    return known;
}

} // namespace sprbedrock::spr
