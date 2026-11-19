// RT Audio (Beta) visual simulation - data producer.
//
// This is NOT a drawing of what the feature is supposed to do. It runs the shipped
// measurement code (spr::measureSppRoom from include/spr/SppRoomMeasurement.hpp) against
// a real voxel room and dumps the actual rays, hits, visibility tests and the resulting
// EFX parameters. tools/rt_audio_sim/render.py draws the figure from that data.
//
// Scenario: a hollow 5x5x5 room (125 air blocks) with a sound source in the middle and
// the listener standing inside the same room. RT Audio measures from the *listener*,
// which is the design's real limitation and shows up honestly in the output.
//
//   tools/rt_audio_sim <out-data.txt> [--door]
//
// --door opens a doorway in one wall so a connected space exists. That is the only way
// to exercise the port chamber, which correctly reports nothing in a sealed room.
#include "spr/SppRoomMeasurement.hpp"

#include <AL/alext.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

// Hollow 5x5x5 room. Interior air occupies x,y,z in [kAirMin, kAirMax] inclusive.
constexpr int kAirMin = 1;
constexpr int kAirMax = 5;
constexpr int kWallMin = 0;
constexpr int kWallMax = 6;

class RoomWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit RoomWorld(bool door) noexcept : door_(door) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.01;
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

    // Stone everywhere.
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }

    bool isSolid(BlockPos b) const noexcept {
        if (b.x >= kAirMin && b.x <= kAirMax && b.y >= kAirMin && b.y <= kAirMax &&
            b.z >= kAirMin && b.z <= kAirMax)
            return false;
        // Doorway: a 2-wide, 3-tall opening through the +x wall, plus the open air beyond
        // it so the rays that leave the room find a connected space rather than a stop.
        if (door_) {
            const bool inDoorway = (b.x > kAirMax) && (b.x <= kWallMax) &&
                                   b.y >= 1 && b.y <= 3 && b.z >= 2 && b.z <= 3;
            if (inDoorway) return false;
        }
        return true;
    }

private:
    static Vec3 faceNormal(Vec3 p, BlockPos b, Vec3 dir) noexcept {
        const double fx = p.x - static_cast<double>(b.x);
        const double fy = p.y - static_cast<double>(b.y);
        const double fz = p.z - static_cast<double>(b.z);
        const double dx = std::min(fx, 1.0 - fx);
        const double dy = std::min(fy, 1.0 - fy);
        const double dz = std::min(fz, 1.0 - fz);
        if (dx <= dy && dx <= dz) return Vec3{dir.x > 0 ? -1.0 : 1.0, 0.0, 0.0};
        if (dy <= dz) return Vec3{0.0, dir.y > 0 ? -1.0 : 1.0, 0.0};
        return Vec3{0.0, 0.0, dir.z > 0 ? -1.0 : 1.0};
    }

    bool door_ = false;
};

struct Segment {
    Vec3 a, b;
    bool visible = true;
    int bounce = 0;
};

}  // namespace

int main(int argc, char** argv) {
    const char* outPath = argc > 1 ? argv[1] : "assets/rt-audio-sim-data.txt";
    bool door = false;
    for (int i = 2; i < argc; ++i)
        if (std::strcmp(argv[i], "--door") == 0) door = true;

    RoomWorld world(door);

    // Source in the middle of the room; listener standing inside it, slightly off-centre
    // so both are distinguishable in the picture.
    const Vec3 source{3.5, 3.5, 3.5};
    const Vec3 listener{3.5, 2.9, 3.5};

    // The runtime runs the environment probe first, then the SPP room measurement which
    // gates on probeIsSane(base.probe). Skipping the probe yields zero rays.
    const sprbedrock::spr::RaycastMeasurement base =
        sprbedrock::spr::measureEnvironment(world, listener, sprbedrock::spr::RaycastSettings{});
    const sprbedrock::spr::SppRoomMeasurement m =
        sprbedrock::spr::measureSppRoom(world, listener, base, nullptr);

    // Re-trace the identical ray set so the picture can show the actual paths. Same ray
    // count, same bounce limit, same visibility rule as measureSppRoom.
    constexpr unsigned kRayCount = 24;
    constexpr unsigned kMaxBounces = 3;
    std::vector<Segment> segments;

    const BlockPos listenerBlock{static_cast<int>(std::floor(listener.x)),
                                 static_cast<int>(std::floor(listener.y)),
                                 static_cast<int>(std::floor(listener.z))};
    for (unsigned ray = 0; ray < kRayCount; ++ray) {
        Vec3 origin = listener;
        Vec3 dir = sprbedrock::spr::detail::sphereDirection(ray, kRayCount);
        double travelled = 0.0;
        for (unsigned bounce = 0; bounce < kMaxBounces; ++bounce) {
            const double legRange = (bounce == 0) ? 96.0 : 48.0;
            const RayHit hit = world.raycast(origin, origin + dir * legRange, &listenerBlock);
            if (!hit.hit) break;
            const double segment = (hit.point - origin).length();
            if (!std::isfinite(segment) || segment < 0.05) break;
            travelled += segment;
            const Vec3 n = hit.normal;
            const Vec3 start = hit.point + n * 0.02;
            const bool visible = !world.raycast(start, listener, &hit.block).hit;
            segments.push_back(Segment{origin, hit.point, visible, static_cast<int>(bounce)});
            dir = dir - n * (2.0 * dir.dot(n));
            origin = start;
        }
    }

    std::FILE* f = std::fopen(outPath, "w");
    if (f == nullptr) return 1;
    const double delay = std::clamp(static_cast<double>(m.meanVisibleDistance) / 343.0, 0.0,
                                    static_cast<double>(AL_EAXREVERB_MAX_REFLECTIONS_DELAY));
    const double gain = 0.55 * static_cast<double>(m.earlyVisibility);
    const bool portOn = m.portDistanceMeters >= 3.0f && m.portVisibility > 1.0e-3f;

    std::fprintf(f, "scenario %s\n", door ? "5x5x5 room + doorway" : "sealed 5x5x5 room");
    std::fprintf(f, "source %.4f %.4f %.4f\n", source.x, source.y, source.z);
    std::fprintf(f, "listener %.4f %.4f %.4f\n", listener.x, listener.y, listener.z);
    std::fprintf(f, "metric valid %d\n", m.valid ? 1 : 0);
    std::fprintf(f, "metric rays %u\n", m.rays);
    std::fprintf(f, "metric visibilityRays %u\n", m.visibilityRays);
    std::fprintf(f, "metric hits %u\n", m.hits);
    std::fprintf(f, "metric visibleReturns %u\n", m.visibleReturns);
    std::fprintf(f, "metric earlyVisibility %.6f\n", static_cast<double>(m.earlyVisibility));
    std::fprintf(f, "metric lateVisibility %.6f\n", static_cast<double>(m.lateVisibility));
    std::fprintf(f, "metric meanVisibleDistance %.6f\n",
                 static_cast<double>(m.meanVisibleDistance));
    std::fprintf(f, "metric portDistance %.6f\n", static_cast<double>(m.portDistanceMeters));
    std::fprintf(f, "metric portVisibility %.6f\n", static_cast<double>(m.portVisibility));
    std::fprintf(f, "metric decaySeconds %.6f\n", static_cast<double>(m.decaySeconds));
    std::fprintf(f, "efx reflectionsDelay %.6f\n", delay);
    std::fprintf(f, "efx reflectionsGain %.6f\n", gain);
    std::fprintf(f, "efx portChamber %d\n", portOn ? 1 : 0);
    std::fprintf(f, "efx baselineDelay 0.001000\n");
    std::fprintf(f, "efx baselineGain 1.180000\n");
    // Room box for drawing.
    std::fprintf(f, "box %d %d %d %d %d %d\n", kWallMin, kWallMin, kWallMin, kWallMax, kWallMax,
                 kWallMax);
    std::fprintf(f, "airbox %d %d %d %d %d %d\n", kAirMin, kAirMin, kAirMin, kAirMax + 1,
                 kAirMax + 1, kAirMax + 1);
    std::fprintf(f, "door %d\n", door ? 1 : 0);
    for (const Segment& s : segments) {
        std::fprintf(f, "seg %.4f %.4f %.4f %.4f %.4f %.4f %d %d\n", s.a.x, s.a.y, s.a.z, s.b.x,
                     s.b.y, s.b.z, s.visible ? 1 : 0, s.bounce);
    }
    std::fclose(f);

    std::printf("[sim] %s\n", door ? "5x5x5 + doorway" : "sealed 5x5x5");
    std::printf("[sim] rays=%u visibleReturns=%u segments=%zu\n", m.rays, m.visibleReturns,
                segments.size());
    std::printf("[sim] earlyVisibility=%.3f meanVisibleDistance=%.2f m\n",
                static_cast<double>(m.earlyVisibility),
                static_cast<double>(m.meanVisibleDistance));
    std::printf("[sim] REFLECTIONS_DELAY=%.4f s  REFLECTIONS_GAIN=%.3f\n", delay, gain);
    std::printf("[sim] port chamber=%s (portDistance=%.2f m, portVisibility=%.3f)\n",
                portOn ? "ON" : "OFF", static_cast<double>(m.portDistanceMeters),
                static_cast<double>(m.portVisibility));
    return 0;
}
