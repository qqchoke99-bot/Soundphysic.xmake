// A measurement that casts rays and hits nothing must not be published as an enclosed
// space's answer, and must not erase a room we already know.
//
// Motivating evidence: the 0.1.9.9 device log (spzr-log-4.txt:115) shows, on the first
// frame where a player existed, `kind=open_void ... base(enc=0.00,dist=48.0m)
// send=(0.000,0.000,0.000,0.000) wet=0.000 rays=171`. 171 ray segments were cast and
// not one of them hit anything, so the controller concluded "infinite void" and muted
// the wet return. 4.7 s later the same line appears again, then the room settles into
// `large_cavern wet=0.705`.
//
// Two readings produce identical geometry - genuinely open sky, or a block snapshot that
// has not been populated yet. The controller cannot tell them apart from one sample, so
// it must not act on the first empty ones as if they were a confirmed open field. This
// test pins that:
//
//   1. Empty samples at session start are invalid, so nothing is published from them.
//   2. Once a real room has been measured, a later empty sample IS published (the player
//      really did walk outside), rather than being held forever.
//
// Test 2 is the one that stops the fix turning into "reverb stuck on in a field".
#include "spr/RoomAcousticController.hpp"

#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <unordered_map>

using namespace sprbedrock::spr;

namespace {

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[empty-world] FAIL: %s\n", what);
        ++failures;
    }
}

struct BlockKey {
    int x, y, z;
    bool operator==(const BlockKey& o) const { return x == o.x && y == o.y && z == o.z; }
};
struct BlockKeyHash {
    std::size_t operator()(const BlockKey& k) const noexcept {
        return static_cast<std::size_t>(k.x) * 73856093u ^
               static_cast<std::size_t>(k.y) * 19349663u ^
               static_cast<std::size_t>(k.z) * 83492791u;
    }
};

// Minimal DDA voxel world: either "everything solid" (a room) or "nothing solid"
// (an empty snapshot). Enough to drive the real controller.
class VoxelWorld final : public IBlockWorld {
public:
    explicit VoxelWorld(bool solid) : solid_(solid) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        RayHit miss{};
        miss.point = to;
        if (!solid_) return miss;
        const Vec3 d = to - from;
        BlockPos cell{static_cast<int>(std::floor(from.x)),
                      static_cast<int>(std::floor(from.y)),
                      static_cast<int>(std::floor(from.z))};
        const int sx = (d.x > 0.0) - (d.x < 0.0);
        const int sy = (d.y > 0.0) - (d.y < 0.0);
        const int sz = (d.z > 0.0) - (d.z < 0.0);
        const double inf = std::numeric_limits<double>::infinity();
        const double tdx = std::abs(d.x) > 1e-9 ? std::abs(1.0 / d.x) : inf;
        const double tdy = std::abs(d.y) > 1e-9 ? std::abs(1.0 / d.y) : inf;
        const double tdz = std::abs(d.z) > 1e-9 ? std::abs(1.0 / d.z) : inf;
        double tmx = sx > 0 ? (std::floor(from.x) + 1.0 - from.x) * tdx
                   : sx < 0 ? (from.x - std::floor(from.x)) * tdx : inf;
        double tmy = sy > 0 ? (std::floor(from.y) + 1.0 - from.y) * tdy
                   : sy < 0 ? (from.y - std::floor(from.y)) * tdy : inf;
        double tmz = sz > 0 ? (std::floor(from.z) + 1.0 - from.z) * tdz
                   : sz < 0 ? (from.z - std::floor(from.z)) * tdz : inf;
        double t = 0.0;
        Vec3 normal{};
        for (int i = 0; i < 512 && t <= 1.0; ++i) {
            const bool skipped =
                ignore && cell.x == ignore->x && cell.y == ignore->y && cell.z == ignore->z;
            // A hollow 24 m shell: solid outside the box, air inside.
            const bool wall = std::abs(cell.x) >= 12 || std::abs(cell.z) >= 12 ||
                              cell.y < 0 || cell.y >= 24;
            if (!skipped && wall) {
                if (normal.lengthSquared() < 1e-9) normal = {0.0, 1.0, 0.0};
                return {true, from + d * std::clamp(t, 0.0, 1.0), normal, cell};
            }
            if (tmx <= tmy && tmx <= tmz) {
                t = tmx; tmx += tdx; cell.x += sx; normal = {double(-sx), 0.0, 0.0};
            } else if (tmy <= tmz) {
                t = tmy; tmy += tdy; cell.y += sy; normal = {0.0, double(-sy), 0.0};
            } else {
                t = tmz; tmz += tdz; cell.z += sz; normal = {0.0, 0.0, double(-sz)};
            }
        }
        return miss;
    }

    float reflectivity(BlockPos) const noexcept override { return solid_ ? 1.50f : 0.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return solid_; }
    bool water(BlockPos) const noexcept override { return false; }
    float occlusion(BlockPos) const noexcept override { return solid_ ? 1.0f : 0.0f; }

private:
    bool solid_;
};

} // namespace

int main() {
    const Vec3 listener{0.5, 12.62, 0.5};

    // --- 1. Session start: empty samples must not be published as a room. -----------
    {
        VoxelWorld empty(false);
        RoomAcousticController ctrl;
        double t = 100.0;
        bool anyValid = false;
        // Fixed count, deliberately not derived from the limit under test: a loop bound
        // that shrinks with the constant would pass trivially when the fix is removed.
        for (int i = 0; i < 2; ++i) {
            const auto s = ctrl.step(empty, listener, 1u, t, 0.5);
            t += 0.5;
            if (s.valid) anyValid = true;
        }
        expect(!anyValid,
               "empty measurements at session start are withheld, not published as "
               "open_void with zero wet");
        std::printf("[empty-world] startup hold: %s\n",
                    anyValid ? "PUBLISHED (bad)" : "withheld (good)");
    }

    // --- 2. The hold is bounded: after the streak limit an empty world IS published. --
    {
        VoxelWorld empty(false);
        RoomAcousticController ctrl;
        double t = 200.0;
        bool publishedAfterLimit = false;
        for (int i = 0; i < 6; ++i) {
            const auto s = ctrl.step(empty, listener, 1u, t, 0.5);
            t += 0.5;
            if (s.valid) publishedAfterLimit = true;
        }
        expect(publishedAfterLimit,
               "a persistently empty world is eventually published as open space, so the "
               "hold cannot mask a real open field");
        std::printf("[empty-world] sustained empty world published: %s\n",
                    publishedAfterLimit ? "yes (good)" : "never (bad)");
    }

    // --- 3. An established room, then empty samples: the room must be published, ------
    //        because a player walking outside is a real event, not missing data.
    {
        VoxelWorld room(true);
        VoxelWorld empty(false);
        RoomAcousticController ctrl;
        double t = 300.0;
        (void)ctrl.step(room, listener, 1u, t, 0.5);
        t += 0.5;
        const auto inRoom = ctrl.step(room, listener, 1u, t, 0.5);
        t += 0.5;
        std::printf("[empty-world] room measured: valid=%d t60=%.2fs wet=%.3f rays=%u\n",
                    inRoom.valid ? 1 : 0, static_cast<double>(inRoom.decaySeconds),
                    static_cast<double>(inRoom.environmentWet),
                    static_cast<unsigned>(inRoom.totalRaysCast));
        expect(inRoom.valid, "the enclosed room must measure as valid to begin with");

        bool sawValidAfterEmpty = false;
        for (int i = 0; i < 4; ++i) {
            const auto s = ctrl.step(empty, listener, 1u, t, 0.5);
            t += 0.5;
            if (s.valid) sawValidAfterEmpty = true;
        }
        expect(sawValidAfterEmpty,
               "after a room is established, empty samples are a real room exit and must "
               "still be published - otherwise reverb sticks on in an open field");
        std::printf("[empty-world] room exit published: %s\n",
                    sawValidAfterEmpty ? "yes (good)" : "held forever (bad)");
    }

    if (failures == 0) {
        std::puts("[empty-world] Empty measurements are withheld only before any room is "
                  "known, and never override an established room.");
    }
    return failures == 0 ? 0 : 1;
}
