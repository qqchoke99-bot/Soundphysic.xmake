#pragma once

// Ray-traced sound visualization (accessibility): rays fire outward from each
// audible sound source and place a dot on the first surface they strike, sized
// by loudness and tagged by sound class - the "deaf sound visualization" from
// the ray-traced audio reference. Pure measurement: no globals, no allocation,
// no rendering. A future on-screen overlay reads the dots; today they go to the
// diagnostic log through BedrockRuntime.
//
// Budget contract: this trace runs on its own small cast counter (VizRayBudget)
// and can never consume the room measurement's 400-cast ceiling or the source
// budget. A denied cast is never treated as a real miss: the trace stops and
// keeps whatever dots it already has.

#include "spr/AcousticEvaluator.hpp" // IBlockWorld, RayHit, Vec3
#include "spr/EnvironmentRaycaster.hpp" // detail::sphereDirection

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace sprbedrock::spr {

// Cosmetic sound classes for dot color/shape. Prefix heuristic over the FMOD
// sound name; wrong guesses are harmless (visual only, never audio state).
enum SoundVizClass : std::uint8_t {
    kSoundVizGeneric = 0,
    kSoundVizMob = 1,
    kSoundVizBlock = 2,
    kSoundVizAmbient = 3,
    kSoundVizMusic = 4,
};

struct SoundVizSource {
    Vec3 position{};
    float loudness = 0.0f; // 0..1 audible strength after occlusion + distance
    std::uint8_t soundClass = kSoundVizGeneric;
};

struct SoundVizDot {
    Vec3 position{};   // world-space hit point on the surface
    float radius = 0.0f; // meters; scales with loudness
    std::uint8_t soundClass = kSoundVizGeneric;
};

struct SoundVizSettings {
    unsigned raysPerSource = 12; // Fibonacci-sphere rays per source
    unsigned maxSources = 6;     // nearest sources first (caller sorts)
    float maxDistance = 48.0f;   // ignore sources further than this from listener
    float maxRayRange = 24.0f;   // dot placement range around each source
    std::uint32_t maxCasts = 96; // hard per-tick ceiling; never the room's 400
};

// Fail-closed cast counter for the visualization only. Same contract as
// RoomRayBudget (denied cast -> not a real miss; stop and report), but with a
// caller-chosen ceiling so accessibility tracing stays bounded.
class VizRayBudget final : public IBlockWorld {
public:
    VizRayBudget(const IBlockWorld& world, std::uint32_t limit) noexcept
        : world_(world), limit_(limit == 0 ? 1u : limit) {}
    bool queriesAvailable() const noexcept override { return world_.queriesAvailable(); }
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        if (casts_ >= limit_) {
            exhausted_ = true;
            RayHit unavailable{};
            unavailable.point = to;
            return unavailable;
        }
        ++casts_;
        return world_.raycast(from, to, ignore);
    }
    MaterialAcoustics acousticsAt(BlockPos p) const noexcept override {
        return world_.acousticsAt(p);
    }
    MaterialAcoustics acousticsAtRayHit(BlockPos p, Vec3 from, Vec3 to) const noexcept override {
        return world_.acousticsAtRayHit(p, from, to);
    }
    float occlusion(BlockPos p) const noexcept override { return world_.occlusion(p); }
    float reflectivity(BlockPos p) const noexcept override { return world_.reflectivity(p); }
    bool sturdyFace(BlockPos p, Vec3 normal) const noexcept override {
        return world_.sturdyFace(p, normal);
    }
    bool water(BlockPos p) const noexcept override { return world_.water(p); }
    std::uint32_t casts() const noexcept { return casts_; }
    std::uint32_t remaining() const noexcept { return limit_ - casts_; }
    bool exhausted() const noexcept { return exhausted_; }

private:
    const IBlockWorld& world_;
    std::uint32_t limit_ = 96;
    mutable std::uint32_t casts_ = 0;
    mutable bool exhausted_ = false;
};

// Prefix heuristic over FMOD sound ids ("mob.zombie.hurt", "block.grass.dig",
// "note.block.bit", "weather.rain", ...). Cosmetic only.
inline std::uint8_t classifySoundName(std::string_view name) noexcept {
    const auto starts = [name](std::string_view prefix) noexcept {
        return name.size() >= prefix.size() && name.compare(0, prefix.size(), prefix) == 0;
    };
    if (starts("note.block.") || starts("music.")) return kSoundVizMusic;
    if (starts("mob.") || starts("entity.") || starts("boss.")) return kSoundVizMob;
    if (starts("block.") || starts("dig.") || starts("step.")) return kSoundVizBlock;
    if (starts("ambient.") || starts("weather.") || starts("liquid.") ||
        starts("fire.") || starts("portal.") || starts("random.water") ||
        starts("random.lava")) {
        return kSoundVizAmbient;
    }
    return kSoundVizGeneric;
}

// Casts rays outward from each source and records first surface hits as dots.
// Sources are consumed in caller order (nearest first), stopping at maxDots,
// maxSources, or the cast ceiling - whichever comes first. Returns the number
// of dots written. Pure and allocation-free.
inline unsigned computeSoundVizDots(const IBlockWorld& world, Vec3 listener,
                                    const SoundVizSource* sources, unsigned sourceCount,
                                    const SoundVizSettings& settings,
                                    SoundVizDot* outDots, unsigned maxDots) noexcept {
    if (!world.queriesAvailable() || sources == nullptr || outDots == nullptr ||
        maxDots == 0 || sourceCount == 0) {
        return 0;
    }
    const unsigned rayCount = std::clamp(settings.raysPerSource, 1u, 64u);
    const unsigned sourceLimit =
        std::min(sourceCount, std::min(settings.maxSources, 64u));
    const float range = std::isfinite(settings.maxRayRange)
        ? std::max(1.0f, settings.maxRayRange) : 24.0f;
    VizRayBudget budget(world, settings.maxCasts);
    unsigned dots = 0;
    for (unsigned s = 0; s < sourceLimit && dots < maxDots; ++s) {
        const SoundVizSource& src = sources[s];
        if (!std::isfinite(src.position.x) || !std::isfinite(src.position.y) ||
            !std::isfinite(src.position.z) || !std::isfinite(src.loudness)) {
            continue;
        }
        const double distance = (src.position - listener).length();
        if (distance > static_cast<double>(settings.maxDistance)) continue;
        const float loudness = std::clamp(src.loudness, 0.0f, 1.0f);
        if (loudness <= 0.0f) continue;
        for (unsigned r = 0; r < rayCount && dots < maxDots; ++r) {
            if (budget.exhausted()) return dots; // fail closed: keep what we have
            const Vec3 dir = detail::sphereDirection(r, rayCount);
            const RayHit hit = budget.raycast(
                src.position, src.position + dir * static_cast<double>(range), nullptr);
            if (!hit.hit) continue;
            SoundVizDot dot;
            dot.position = hit.point;
            // Video behavior: dot size scales with loudness. Floor keeps quiet
            // sounds visible; ceiling keeps a close loud source from filling
            // the screen when a renderer eventually draws these.
            dot.radius = 0.12f + 0.55f * loudness;
            dot.soundClass = src.soundClass;
            outDots[dots++] = dot;
        }
    }
    return dots;
}

} // namespace sprbedrock::spr
