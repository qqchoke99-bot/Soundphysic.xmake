// Does sound escaping a sealed room through a one-block hole get heard, and does the
// listener's position decide how clearly?
//
// The user-visible requirement: a source sealed in a room with a single 1x1 opening should
// be audible outside it, clearly when the listener lines up with the opening, and muffled
// then blocked as they move off to the side.
//
// This also pins the aperture-attenuation fix. Before it, the on-axis case measured
// occlusion exactly 0.00 / gain 1.000 / cutoff 1.000, i.e. a one-block hole sounded
// identical to an open doorway, because the sightline minimum happily found the hole.
//
// Geometry (block units):
//        x: 1..6     7..8        9..13
//          [ room A ]  [ wall ]   [ room B ]
//                     ^ 1x1 hole through both wall layers
#include "spr/AcousticEvaluator.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[aperture] FAIL: %s\n", what);
        ++failures;
    }
}

class GapWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit GapWorld(bool hole) noexcept : hole_(hole) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.004;
        const int steps = static_cast<int>(length / kStep);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore != nullptr && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z)
                continue;
            if (!isSolid(b)) continue;
            RayHit hit;
            hit.hit = true;
            hit.block = b;
            hit.point = p;
            hit.normal = faceNormal(p, b, dir);
            return hit;
        }
        return {};
    }

    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }

    bool isSolid(BlockPos b) const noexcept {
        // The hole is punched through BOTH wall layers (x = 7 and x = 8) at y=2, z=2. Opening
        // only one layer leaves the room sealed and every measurement silently wrong.
        if (hole_ && b.x >= 7 && b.x <= 8 && b.y == 2 && b.z == 2) return false;
        const bool roomA = b.x >= 1 && b.x <= 6 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        const bool roomB = b.x >= 9 && b.x <= 13 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        return !(roomA || roomB);
    }

private:
    static Vec3 faceNormal(Vec3 p, BlockPos b, Vec3 dir) noexcept {
        const double fx = p.x - b.x, fy = p.y - b.y, fz = p.z - b.z;
        const double dx = std::min(fx, 1.0 - fx);
        const double dy = std::min(fy, 1.0 - fy);
        const double dz = std::min(fz, 1.0 - fz);
        if (dx <= dy && dx <= dz) return Vec3{dir.x > 0 ? -1.0 : 1.0, 0.0, 0.0};
        if (dy <= dz) return Vec3{0.0, dir.y > 0 ? -1.0 : 1.0, 0.0};
        return Vec3{0.0, 0.0, dir.z > 0 ? -1.0 : 1.0};
    }

    bool hole_ = false;
};

sprbedrock::spr::AcousticResult measure(const GapWorld& world, Vec3 listener) {
    sprbedrock::spr::SoundInput in;
    in.source = Vec3{3.5, 2.5, 2.5};
    in.listener = listener;
    in.sourceMaxDistance = 64.0f;
    return sprbedrock::spr::AcousticEvaluator::evaluate(
        world, sprbedrock::spr::SoundPhysicsConfig{}, in);
}

}  // namespace

int main() {
    const GapWorld holed(true);
    const GapWorld sealed(false);

    // --- A listener lined up with the hole hears it, but not for free. ---------------
    const auto onAxis = measure(holed, Vec3{11.5, 2.5, 2.5});
    std::printf("[aperture] on axis through 1x1 hole: occl=%.2f gain=%.3f cutoff=%.3f\n",
                onAxis.occlusion, static_cast<double>(onAxis.directGain),
                static_cast<double>(onAxis.directCutoff));
    expect(onAxis.occlusion > 1.0e-6,
           "a one-block hole must not read as an unobstructed path - a hole is not a "
           "doorway (this is the aperture fix; before it occlusion measured 0.00 here)");
    expect(onAxis.occlusion < 2.0,
           "hearing through a one-block hole must stay far cheaper than a solid wall");
    expect(onAxis.directGain < 1.0f,
           "sound squeezing through a small opening must be attenuated even on axis");
    expect(onAxis.directCutoff < 1.0f,
           "sound squeezing through a small opening must be slightly dulled even on axis");

    // The live FMOD source path uses evaluateDirectOcclusion. Verify it against
    // the same sealed two-block wall, independently of the room evaluator.
    sprbedrock::spr::SoundInput liveInput;
    liveInput.source = Vec3{3.5, 2.5, 2.5};
    liveInput.listener = Vec3{11.5, 2.5, 2.5};
    liveInput.sourceMaxDistance = 64.0f;
    const sprbedrock::spr::OcclusionModeFlags liveModes{true, true, true, true};
    const auto liveSealed = sprbedrock::spr::AcousticEvaluator::evaluateDirectOcclusion(
        sealed, sprbedrock::spr::SoundPhysicsConfig{}, liveInput, liveModes);
    expect(liveSealed.evaluated && liveSealed.occlusion >= 2.0 &&
               liveSealed.directGain < 0.03f && liveSealed.directCutoff < 0.1f,
           "live direct path strongly attenuates through a sealed two-block wall");
    liveInput.listener = Vec3{5.5, 2.5, 2.5};
    const auto liveClear = sprbedrock::spr::AcousticEvaluator::evaluateDirectOcclusion(
        sealed, sprbedrock::spr::SoundPhysicsConfig{}, liveInput, liveModes);
    expect(liveClear.evaluated && liveClear.occlusion == 0.0 && liveClear.directGain == 1.0f,
           "live direct path remains clear within the same room");

    // --- Off axis is progressively worse, and eventually blocked. --------------------
    const auto off2 = measure(holed, Vec3{11.5, 2.5, 4.5});
    const auto off4 = measure(holed, Vec3{11.5, 2.5, 6.5});
    std::printf("[aperture] 2 blocks off axis: occl=%.2f gain=%.3f\n", off2.occlusion,
                static_cast<double>(off2.directGain));
    std::printf("[aperture] 4 blocks off axis: occl=%.2f gain=%.3f\n", off4.occlusion,
                static_cast<double>(off4.directGain));
    expect(off2.occlusion > onAxis.occlusion,
           "moving off the axis of the opening must occlude more than standing in line");
    expect(off4.directGain < off2.directGain,
           "occlusion must keep worsening with distance off the opening's axis");

    // --- Control: same room with the hole filled in. --------------------------------
    const auto sealedResult = measure(sealed, Vec3{11.5, 2.5, 2.5});
    std::printf("[aperture] control, no hole: occl=%.2f gain=%.3f\n", sealedResult.occlusion,
                static_cast<double>(sealedResult.directGain));
    expect(sealedResult.occlusion > onAxis.occlusion,
           "without a hole the source must be more occluded than through it - otherwise "
           "the measurement is not reacting to the opening at all");

    // --- The wet path must respect the same wall the dry path does. -----------------
    //
    // This is the "sound leaks out when the repeat plays" bug. A ray that bounces inside
    // the source's sealed room and dies in the wall facing the listener used to still
    // deposit reverb energy, so a source behind a solid wall sent about half of an
    // unoccluded path's reverb even though its direct sound was cut. Before the wet-return
    // gate, this measured occl 2.00, directGain 0.549, reverb sends 0.503 0.503 0.503.
    // The current dry-path transmission regression is asserted below separately.
    {
        const auto behindWall = measure(sealed, Vec3{11.5, 2.5, 2.5});
        const auto sameRoom = measure(sealed, Vec3{5.5, 2.5, 2.5});
        std::printf("[aperture] behind solid wall: directGain=%.3f sends=%.3f %.3f %.3f %.3f "
                    "echo=%.3f\n",
                    static_cast<double>(behindWall.directGain),
                    static_cast<double>(behindWall.sendGain[0]),
                    static_cast<double>(behindWall.sendGain[1]),
                    static_cast<double>(behindWall.sendGain[2]),
                    static_cast<double>(behindWall.sendGain[3]),
                    static_cast<double>(behindWall.echoSendGain));
        expect(sameRoom.sendGain[1] > 0.5f,
               "an unobstructed source must still drive the reverb - the leak fix must not "
               "silence legitimate reflections");
        expect(behindWall.directGain < 0.02f,
               "two solid wall blocks must not leave the dry source at half loudness");

        // Reverse the source/listener roles: path transmission is reciprocal, so a source
        // outside and listener sealed inside must receive the same wall attenuation.
        sprbedrock::spr::SoundInput reverse;
        reverse.source = Vec3{11.5, 2.5, 2.5};
        reverse.listener = Vec3{3.5, 2.5, 2.5};
        reverse.sourceMaxDistance = 64.0f;
        const auto reverseWall = sprbedrock::spr::AcousticEvaluator::evaluate(
            sealed, sprbedrock::spr::SoundPhysicsConfig{}, reverse);
        expect(reverseWall.directGain < 0.02f,
               "solid-wall attenuation must work in either source/listener direction");
        for (int i = 0; i < 4; ++i) {
            expect(reverseWall.sendGain[i] < 0.02f,
                   "reversing source/listener across a solid wall must not create a wet leak");
        }
        for (int i = 0; i < 4; ++i) {
            expect(behindWall.sendGain[i] < 0.02f,
                   "a source behind a solid wall must not send reverb energy to the "
                   "listener in a different room - that is the audible leak");
        }
        expect(behindWall.echoSendGain < 0.02f,
               "a source behind a solid wall must not send echo to the listener either");

        // An opening must still let some wet energy through: it is a hole, not a wall.
        const auto throughHole = measure(holed, Vec3{11.5, 2.5, 2.5});
        std::printf("[aperture] through 1x1 hole: sends=%.3f %.3f %.3f %.3f\n",
                    static_cast<double>(throughHole.sendGain[0]),
                    static_cast<double>(throughHole.sendGain[1]),
                    static_cast<double>(throughHole.sendGain[2]),
                    static_cast<double>(throughHole.sendGain[3]));
        expect(throughHole.sendGain[1] > 0.05f,
               "an opening must still pass reflected energy, otherwise the gate is too "
               "aggressive and every doorway would go silent");
    }

    // --- Inside the source's own room nothing is occluded. --------------------------
    const auto inside = measure(holed, Vec3{5.5, 2.5, 2.5});
    expect(inside.occlusion < 1.0e-6 && inside.directGain > 0.999f,
           "a listener in the same room as the source hears it clearly");

    if (failures == 0) {
        std::puts("[aperture] a one-block hole passes audible sound, attenuates it like an "
                  "opening rather than a doorway, and worsens as the listener leaves the axis.");
    }
    return failures == 0 ? 0 : 1;
}
