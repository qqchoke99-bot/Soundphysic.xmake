// Sound visualization (accessibility): ray-traced dots from source rays.
// Unrun alongside the rest of the suite; syntax-checked only.
#include "spr/SoundVisualization.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/GamePosition.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace sprbedrock;

namespace {

struct Room {
    int radius;
    bool ceiling;
    bool empty;
};

bool solid(void* raw, const std::int32_t* p) {
    auto& r = *static_cast<Room*>(raw);
    if (r.empty) return false;
    return p[1] <= -r.radius || (r.ceiling && p[1] >= r.radius) ||
           std::abs(p[0]) >= r.radius || std::abs(p[2]) >= r.radius;
}

// World that cannot answer queries: the engine must return zero dots.
struct OfflineWorld final : spr::IBlockWorld {
    bool queriesAvailable() const noexcept override { return false; }
    spr::RayHit raycast(spr::Vec3, spr::Vec3, const spr::BlockPos*) const noexcept override {
        return {};
    }
    float occlusion(spr::BlockPos) const noexcept override { return 0.0f; }
    float reflectivity(spr::BlockPos) const noexcept override { return 1.0f; }
    bool sturdyFace(spr::BlockPos, spr::Vec3) const noexcept override { return false; }
    bool water(spr::BlockPos) const noexcept override { return false; }
};

} // namespace

int main() {
    // Sound-name classification (cosmetic classes for dot color/shape).
    assert(spr::classifySoundName("mob.zombie.hurt") == spr::kSoundVizMob);
    assert(spr::classifySoundName("entity.skeleton.shoot") == spr::kSoundVizMob);
    assert(spr::classifySoundName("boss.wither.spawn") == spr::kSoundVizMob);
    assert(spr::classifySoundName("block.grass.break") == spr::kSoundVizBlock);
    assert(spr::classifySoundName("dig.stone") == spr::kSoundVizBlock);
    assert(spr::classifySoundName("step.cloth") == spr::kSoundVizBlock);
    assert(spr::classifySoundName("note.block.bit") == spr::kSoundVizMusic);
    assert(spr::classifySoundName("music.game") == spr::kSoundVizMusic);
    assert(spr::classifySoundName("weather.rain") == spr::kSoundVizAmbient);
    assert(spr::classifySoundName("ambient.cave") == spr::kSoundVizAmbient);
    assert(spr::classifySoundName("liquid.water") == spr::kSoundVizAmbient);
    assert(spr::classifySoundName("random.orb") == spr::kSoundVizGeneric);
    assert(spr::classifySoundName("") == spr::kSoundVizGeneric);

    bedrock::BedrockBlockWorld world;
    Room room{8, true, false};
    world.bind(&room, solid, std::this_thread::get_id(), .5f);

    const spr::Vec3 listener{0.5, 0.5, 0.5};
    spr::SoundVizSource src;
    src.position = spr::Vec3{2.5, 1.5, 0.5};
    src.loudness = 1.0f;
    src.soundClass = spr::kSoundVizMob;

    spr::SoundVizSettings settings; // defaults: 12 rays, 24 m range, 96 casts
    spr::SoundVizDot dots[24];
    const unsigned n = spr::computeSoundVizDots(
        world, listener, &src, 1, settings, dots, 24);
    assert(n > 0);
    for (unsigned i = 0; i < n; ++i) {
        assert(dots[i].soundClass == spr::kSoundVizMob);
        // Full loudness -> 0.12 + 0.55 = 0.67 m radius.
        assert(dots[i].radius > 0.66f && dots[i].radius < 0.68f);
        assert(std::isfinite(dots[i].position.x) &&
               std::isfinite(dots[i].position.y) &&
               std::isfinite(dots[i].position.z));
        // Every dot sits on a surface inside the sealed room.
        assert(std::abs(dots[i].position.x) <= 8.0 &&
               std::abs(dots[i].position.z) <= 8.0);
    }

    // Quieter source -> strictly smaller dots (size scales with loudness).
    src.loudness = 0.2f;
    spr::SoundVizDot quiet[24];
    const unsigned qn = spr::computeSoundVizDots(
        world, listener, &src, 1, settings, quiet, 24);
    assert(qn > 0 && quiet[0].radius < dots[0].radius);
    assert(quiet[0].radius > 0.22f && quiet[0].radius < 0.24f);

    // Inaudible source places no dots.
    src.loudness = 0.0f;
    assert(spr::computeSoundVizDots(world, listener, &src, 1, settings,
                                    dots, 24) == 0);

    // Source beyond maxDistance is ignored.
    src.loudness = 1.0f;
    src.position = spr::Vec3{500.0, 0.5, 0.5};
    assert(spr::computeSoundVizDots(world, listener, &src, 1, settings,
                                    dots, 24) == 0);

    // The dot budget caps output even when more surfaces are reachable.
    src.position = spr::Vec3{2.5, 1.5, 0.5};
    spr::SoundVizDot small[3];
    const unsigned capped = spr::computeSoundVizDots(
        world, listener, &src, 1, settings, small, 3);
    assert(capped == 3);

    // Cast ceiling: a denied cast is never a real miss - the budget stops,
    // reports exhausted, and the trace keeps what it already has.
    spr::VizRayBudget budget(world, 5);
    for (int i = 0; i < 8; ++i) {
        (void)budget.raycast(listener, listener + spr::Vec3{1.0, 0.0, 0.0},
                             nullptr);
    }
    assert(budget.casts() == 5 && budget.exhausted() && budget.remaining() == 0);
    const spr::RayHit denied =
        budget.raycast(listener, listener + spr::Vec3{0.0, 1.0, 0.0}, nullptr);
    assert(!denied.hit && denied.point.y == listener.y + 1.0);

    // An unavailable world yields zero dots without touching the budget.
    OfflineWorld offline;
    assert(spr::computeSoundVizDots(offline, listener, &src, 1, settings,
                                    dots, 24) == 0);

    std::printf("sound visualization checks passed (%u dots)\n", n);
    return 0;
}
