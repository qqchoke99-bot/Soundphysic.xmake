// Comprehensive geometry, transition, material, block-edit, dimension, invalid-input,
// cadence, and game-thread ray-budget regression suite for SPZR's additive horizontal +
// vertical + SPP + original SPR RoomAcousticController.

#include "spr/RoomAcousticController.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <unordered_map>
#include <vector>

using namespace sprbedrock::spr;

namespace {

int g_failures = 0;

void check(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "[room-ctrl] FAIL: %s\n", msg);
        ++g_failures;
    }
}

float maxBand(const AcousticResult& r) {
    return *std::max_element(r.sendGain.begin(), r.sendGain.end());
}

bool allFinite(const RoomAcousticSnapshot& s) {
    const auto& a = s.acoustics;
    if (!std::isfinite(s.environmentWet) || !std::isfinite(s.decaySeconds) ||
        !std::isfinite(s.density) || !std::isfinite(s.gainHF))
        return false;
    for (float g : a.sendGain) if (!std::isfinite(g) || g < 0.0f || g > 1.0f) return false;
    for (float c : a.sendCutoff) if (!std::isfinite(c) || c < 0.0f || c > 1.0f) return false;
    return std::isfinite(a.echoSendGain) && a.echoSendGain >= 0.0f && a.echoSendGain <= 1.0f &&
           std::isfinite(a.echoDelay) && std::isfinite(a.echoLrDelay) &&
           std::isfinite(a.echoDamping) && std::isfinite(a.echoFeedback) &&
           std::isfinite(a.echoSpread);
}

struct BlockKey {
    int x, y, z;
    bool operator==(const BlockKey& o) const noexcept {
        return x == o.x && y == o.y && z == o.z;
    }
};
struct BlockKeyHash {
    std::size_t operator()(const BlockKey& k) const noexcept {
        std::size_t h = static_cast<std::uint32_t>(k.x) * 73856093u;
        h ^= static_cast<std::uint32_t>(k.y) * 19349663u;
        h ^= static_cast<std::uint32_t>(k.z) * 83492791u;
        return h;
    }
};

// Fast procedural + editable voxel world implementing IBlockWorld with exact DDA and
// instrumentation counters for game-thread budget verification.
class SyntheticWorld final : public IBlockWorld {
public:
    using SolidPred = std::function<float(BlockPos)>; // returns reflectivity > 0 if solid

    explicit SyntheticWorld(SolidPred pred) : pred_(std::move(pred)) {}

    void setOverride(BlockPos p, float refl) { overrides_[{p.x, p.y, p.z}] = refl; }
    void clearOverrides() { overrides_.clear(); }
    void resetCounters() const noexcept { raycastCalls = 0; voxelQueries = 0; }

    mutable std::uint64_t raycastCalls = 0;
    mutable std::uint64_t voxelQueries = 0;
    bool underwater = false;

    float queryRefl(BlockPos p) const noexcept {
        ++voxelQueries;
        if (!overrides_.empty()) {
            const auto it = overrides_.find({p.x, p.y, p.z});
            if (it != overrides_.end()) return it->second;
        }
        return pred_ ? pred_(p) : 0.0f;
    }

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        ++raycastCalls;
        RayHit miss{};
        miss.point = to;
        const Vec3 d = to - from;
        if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z)) return miss;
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
        for (int i = 0; i < 1024 && t <= 1.0; ++i) {
            const bool skipped =
                ignore && cell.x == ignore->x && cell.y == ignore->y && cell.z == ignore->z;
            if (!skipped && queryRefl(cell) > 0.0f) {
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

    float reflectivity(BlockPos block) const noexcept override { return queryRefl(block); }
    bool sturdyFace(BlockPos block, Vec3) const noexcept override { return queryRefl(block) > 0.0f; }
    bool water(BlockPos) const noexcept override { return underwater; }
    float occlusion(BlockPos block) const noexcept override {
        return queryRefl(block) > 0.0f ? 0.5f : 0.0f;
    }

private:
    SolidPred pred_;
    std::unordered_map<BlockKey, float, BlockKeyHash> overrides_;
};

constexpr float kStone = 1.50f;
constexpr float kNetherrack = 1.15f;
constexpr float kWood = 0.40f;
constexpr float kGrass = 0.35f;
constexpr float kLeaves = 0.15f;
constexpr float kWool = 0.10f;

RoomAcousticSnapshot evalFresh(const SyntheticWorld& w, Vec3 listener = {0.5, 2.62, 0.5}) {
    RoomAcousticController ctrl;
    return ctrl.evaluateNow(w, listener, 0.5f);
}

} // namespace

int main() {
    // 1. Flat open field (ground at y <= 0, open sky, zero walls).
    SyntheticWorld openField([](BlockPos p) { return p.y <= 0 ? kGrass : 0.0f; });
    const auto field = evalFresh(openField);
    RoomAcousticController qualityController;
    const auto standard = qualityController.evaluateNow(openField, {0.5, 2.62, 0.5}, 0.5f);
    check(standard.base.raysCast == 32 && standard.directional.raysCast >= 68,
          "Ray Master off uses the original room probe counts");
    qualityController.setRayCounts({200, 200, 32});
    qualityController.reset();
    openField.resetCounters();
    const auto high = qualityController.evaluateNow(openField, {0.5, 2.62, 0.5}, 0.5f);
    check(high.base.raysCast == 68 && high.directionalPrimaryRays == 68 &&
              high.directional.raysCast >= 68 &&
              high.totalRaysCast <= 400 && openField.raycastCalls <= 400,
          "high quality respects the shared room budget");
    qualityController.setUseMeasuredRoomGeometry(true);
    qualityController.reset();
    openField.resetCounters();
    qualityController.evaluateNow(openField, {0.5, 2.62, 0.5}, 0.5f);
    check(openField.raycastCalls <= 400, "optional chord paths share the 400-ray budget");
    qualityController.setUseMeasuredRoomGeometry(false);
    qualityController.setRayCounts({80, 137, 16});
    qualityController.reset();
    const auto custom = qualityController.evaluateNow(openField, {0.5, 2.62, 0.5}, 0.5f);
    check(custom.base.raysCast == 68 && custom.directionalPrimaryRays == 68 && custom.directional.raysCast >= 68 && custom.totalRaysCast <= 400 &&
              qualityController.rayCounts().primary == 16,
          "custom ray counts reach the room controller");
    qualityController.setRayCounts({32, 68, 24});
    qualityController.reset();
    const auto restored = qualityController.evaluateNow(openField, {0.5, 2.62, 0.5}, 0.5f);
    check(restored.base.raysCast == 32 && restored.directional.raysCast == standard.directional.raysCast,
          "turning Ray Master off restores original probe counts without disabling acoustics");
    check(field.valid && allFinite(field), "open field valid and finite");
    check(field.directional.spaceKind == AcousticSpaceKind::OpenField, "open field classified");
    check(!field.inputAuthorized && !field.reverbAuthorized && !field.echoAuthorized,
          "open field strictly unauthorized (zero wet input)");
    check(field.environmentWet == 0.0f && maxBand(field.acoustics) == 0.0f &&
              field.acoustics.echoSendGain == 0.0f && field.decaySeconds == 0.0f,
          "open field zeroes wet, all 4 reverb bands, echo send, and decay");
    check(field.directional.wallHits == 0 &&
              field.directional.wallUnresolved == 24 &&
              field.directional.ceilingHits == 0 &&
              field.directional.ceilingUnresolved == 21 &&
              field.directional.nadirHit && field.directional.floorDistance > 1.5f &&
              field.directional.floorDistance < 1.8f,
          "open field tracks explicit unresolved wall/ceiling counts and exact floor distance");

    // 2. End void and small floating End island (non-Overworld, no skylight dependence).
    SyntheticWorld endVoid([](BlockPos) { return 0.0f; });
    const auto voidSnap = evalFresh(endVoid);
    check(voidSnap.directional.spaceKind == AcousticSpaceKind::OpenVoid &&
              !voidSnap.inputAuthorized && voidSnap.environmentWet == 0.0f,
          "End void strictly silent");

    SyntheticWorld endIsland([](BlockPos p) {
        return (p.y <= 0 && p.y >= -4 && std::abs(p.x) <= 8 && std::abs(p.z) <= 8)
                   ? kStone : 0.0f;
    });
    const auto islandSnap = evalFresh(endIsland);
    check(!islandSnap.inputAuthorized && islandSnap.environmentWet == 0.0f,
          "open End stone platform strictly silent despite hard stone floor");

    // 3. Anti-binary-roof regression: single floating block AND small lone tree overhead
    // in open plains must NOT classify as a cave or trigger indoor reverb!
    SyntheticWorld loneBlock([](BlockPos p) {
        if (p.y <= 0) return kGrass;
        if (p.x == 0 && p.z == 0 && p.y == 6) return kStone; // directly above zenith!
        return 0.0f;
    });
    const auto loneSnap = evalFresh(loneBlock);
    check(loneSnap.directional.zenithHit && loneSnap.directional.ceilingHits == 1,
          "single overhead block registers only zenith ray (1/9 coverage)");
    check(!loneSnap.spp.roofDetected && !loneSnap.reverbAuthorized &&
              !loneSnap.echoAuthorized && loneSnap.environmentWet == 0.0f,
          "single floating block overhead does NOT trigger false cave reverb");

    SyntheticWorld smallCanopy([](BlockPos p) {
        if (p.y <= 0) return kGrass;
        if (p.y == 7 && std::abs(p.x) <= 1 && std::abs(p.z) <= 1) return kLeaves;
        return 0.0f;
    });
    const auto canopySnap = evalFresh(smallCanopy);
    check(!canopySnap.reverbAuthorized && !canopySnap.echoAuthorized,
          "small 3x3 leaf cluster overhead in open field stays silent");

    // 4. Open-air porch / pavilion shelter (13x13 roof at y=5, zero walls).
    SyntheticWorld shelter([](BlockPos p) {
        if (p.y <= 0) return kWood;
        if (p.y == 5 && std::abs(p.x) <= 6 && std::abs(p.z) <= 6) return kWood;
        return 0.0f;
    });
    const auto shelterSnap = evalFresh(shelter);
    check(shelterSnap.valid && allFinite(shelterSnap), "shelter valid and finite");
    check(shelterSnap.directional.spaceKind == AcousticSpaceKind::Shelter,
          "wide low roof without walls classified as Shelter, not cave");
    check(shelterSnap.reverbAuthorized && !shelterSnap.echoAuthorized,
          "shelter has subtle early reflection and zero echo");
    check(shelterSnap.decaySeconds >= 0.14f && shelterSnap.decaySeconds <= 0.55f &&
              shelterSnap.environmentWet <= 0.30f &&
              shelterSnap.acoustics.sendGain[3] == 0.0f,
          "shelter decay is short and bounded with zero cavern band-3 wash");

    // A thick hard roof alone must not turn an open pavilion into a cavern.
    SyntheticWorld thickPavilion([](BlockPos p) {
        if (p.y <= 0) return kStone;
        if (p.y >= 5 && p.y <= 8 && std::abs(p.x) <= 8 && std::abs(p.z) <= 8)
            return kStone;
        return 0.0f;
    });
    const auto thickPavilionSnap = evalFresh(thickPavilion);
    check(thickPavilionSnap.valid && allFinite(thickPavilionSnap) &&
              thickPavilionSnap.directional.spaceKind != AcousticSpaceKind::LargeCavern &&
              thickPavilionSnap.acoustics.sendGain[3] == 0.0f &&
              thickPavilionSnap.totalRaysCast <= 400,
          "thick open pavilion does not acquire cavern reverb");

    // 5. Sheer outdoor mountain cliff (single hard stone wall at x = +24, height 30 m,
    // completely open sky and 3 open sides): echo-only open reflection!
    SyntheticWorld cliffWorld([](BlockPos p) {
        if (p.y <= 0) return kGrass;
        if (p.x >= 24 && p.y <= 30 && std::abs(p.z) <= 45) return kStone;
        return 0.0f;
    });
    const auto cliffSnap = evalFresh(cliffWorld);
    check(cliffSnap.directional.spaceKind == AcousticSpaceKind::Cliff,
          "single sheer stone cliff classified as Cliff");
    check(!cliffSnap.reverbAuthorized && cliffSnap.echoAuthorized &&
              cliffSnap.inputAuthorized && cliffSnap.acoustics.echoSendGain > 0.05f &&
              cliffSnap.acoustics.echoFeedback <= 0.30f,
          "open cliff authorizes discrete single-slap echo with zero indoor reverb");

    // 6. Open-top stone canyon / ravine (walls at x = +-12, height 26 m, open Z & sky).
    SyntheticWorld canyonWorld([](BlockPos p) {
        if (p.y <= 0) return kStone;
        if (std::abs(p.x) >= 12 && p.y <= 26) return kStone;
        return 0.0f;
    });
    const auto canyonSnap = evalFresh(canyonWorld);
    check(canyonSnap.directional.spaceKind == AcousticSpaceKind::Canyon,
          "parallel open-top cliffs classified as Canyon");
    check(canyonSnap.directional.ceilingHits == 0 &&
              canyonSnap.directional.opposingWallPairs >= 2 &&
              canyonSnap.directional.openCorridorAxes >= 1,
          "canyon measures opposing horizontal walls, open corridor axis, and open top");
    check(canyonSnap.echoAuthorized &&
              canyonSnap.acoustics.echoSendGain > cliffSnap.acoustics.echoSendGain &&
              canyonSnap.acoustics.echoFeedback > cliffSnap.acoustics.echoFeedback,
          "two-walled canyon produces stronger, more repeating echo than single cliff");

    // 7. Narrow 1x2 strip-mine tunnel AND 3x3 long stone tunnel (open along Z).
    SyntheticWorld stripMine([](BlockPos p) {
        if (p.y <= 0 || p.y >= 3) return kStone; // 2-block-tall air: y = 1, 2
        if (p.x != 0) return kStone;              // 1-block-wide air: x = 0
        return 0.0f;                              // open Z corridor
    });
    const auto stripSnap = evalFresh(stripMine, {0.5, 2.62, 0.5});
    check(stripSnap.directional.spaceKind == AcousticSpaceKind::Tunnel,
          "1x2 strip mine detected as Tunnel including ceiling 0.38m above 1.62m eyes");
    check(stripSnap.directional.zenithHit && stripSnap.directional.zenithDistance < 0.6f &&
              stripSnap.directional.minLateralSpan <= 1.2f &&
              stripSnap.directional.corridorLength > 150.0f,
          "strip mine measures tight width, low ceiling, and long corridor reach");
    check(!stripSnap.directional.corridorLengthFullyResolved &&
              stripSnap.directional.confirmedCorridorSpan < stripSnap.directional.corridorLength,
          "unresolved tunnel ends are distinguished from confirmed reflecting walls");
    RoomAcousticController stripRt;
    stripRt.setUseMeasuredRoomGeometry(true);
    const auto stripRtSnap = stripRt.evaluateNow(stripMine, {0.5, 2.62, 0.5}, 0.5f);
    check(stripRtSnap.valid && allFinite(stripRtSnap) && stripRtSnap.totalRaysCast <= 400,
          "RT tunnel correction remains finite within the shared room ray budget");
    // Probe offset must point along open Z axis, NEVER into solid +-X wall!
    check(std::abs(stripSnap.directional.clearProbeOffset.x) < 0.1 &&
              std::abs(stripSnap.directional.clearProbeOffset.z) > 0.5,
          "virtual probe source avoids adjacent +X wall and chooses open tunnel axis");
    check(stripSnap.reverbAuthorized &&
              stripSnap.acoustics.sendGain[0] > stripSnap.acoustics.sendGain[3],
          "tunnel favors tight early reflections over cavern band 3");

    // 7b. A long bore must produce an actual tail, not just a wet smear.
    //
    // Reported as "1 wide x 2 high x very long tunnel: it feels only wet but there is no
    // reverb return". Two independent defects produced exactly that:
    //   * the EFX modal density was derived from the tunnel's CROSS-SECTION (minLat * 1.6
    //     = 2.5 m), so a 150-block bore was rendered with a 2.5 m closet's echo spacing and
    //     density collapsed to OpenAL's 0.00 floor - all taps in one short cluster;
    //   * the Sabine box was capped at a 24 m stub and plain Sabine saturates over a tube,
    //     so T60 stayed ~0.1 s no matter how far the tunnel ran.
    // Both are asserted here, in the ordering and in the length dependence.
    auto boreWorld = [](float mat, int halfLen) {
        return SyntheticWorld([=](BlockPos p) {
            if (std::abs(p.z) > halfLen) return mat; // capped ends
            if (p.y <= 0 || p.y >= 3) return mat;    // 2-block-tall air: y = 1, 2
            if (p.x != 0) return mat;                // 1-block-wide air: x = 0
            return 0.0f;
        });
    };
    const auto longStoneBore = evalFresh(boreWorld(kStone, 80), {0.5, 2.62, 0.5});
    const auto shortStoneBore = evalFresh(boreWorld(kStone, 4), {0.5, 2.62, 0.5});
    const auto mediumStoneBore = evalFresh(boreWorld(kStone, 20), {0.5, 2.62, 0.5});
    const auto longDirtBore = evalFresh(boreWorld(kGrass, 80), {0.5, 2.62, 0.5});
    std::fprintf(stderr,
                 "[room-ctrl] bore 1x2 stone 160m: t60=%.2fs density=%.3f | stone 8m: t60=%.2fs "
                 "density=%.3f | dirt 160m: t60=%.2fs\n",
                 longStoneBore.decaySeconds, longStoneBore.density, shortStoneBore.decaySeconds,
                 shortStoneBore.density, longDirtBore.decaySeconds);
    check(longStoneBore.directional.spaceKind == AcousticSpaceKind::Tunnel,
          "long 1x2 bore still classified as Tunnel");
    check(longStoneBore.density >= 0.35f,
          "long bore has real modal density (not the 0.00 closet floor)");
    check(longStoneBore.decaySeconds >= 0.70f,
          "long bore sustains an audible reverb tail (>= 0.70 s)");
    check(longStoneBore.decaySeconds > 1.6f * shortStoneBore.decaySeconds,
          "bore tail grows with axial length instead of saturating at a 24 m stub");
    check(mediumStoneBore.decaySeconds > shortStoneBore.decaySeconds &&
              longStoneBore.decaySeconds > mediumStoneBore.decaySeconds,
          "stone bore tail grows consistently from short to medium to long");
    RoomAcousticController highBoreController;
    highBoreController.setRayCounts(rayCountsForPreset(RayPreset::High, {}));
    const auto highBore = highBoreController.evaluateNow(boreWorld(kStone, 80), {0.5, 2.62, 0.5});
    std::printf("[room-ctrl] highBore: valid=%d kind=%s decay=%.3f total=%u\n",
                highBore.valid ? 1 : 0, spaceKindName(highBore.directional.spaceKind),
                static_cast<double>(highBore.decaySeconds),
                static_cast<unsigned>(highBore.totalRaysCast));
    check(highBore.valid && highBore.directional.spaceKind == AcousticSpaceKind::Tunnel &&
              highBore.decaySeconds >= 0.70f && highBore.totalRaysCast <= 400,
          "high preset keeps a long tunnel tail within the room ray ceiling");
    // Every selectable directional count must retain cardinal axes. The old
    // even-only ring missed north/south when its sector count was not divisible by four.
    const auto zBore = boreWorld(kStone, 80);
    const SyntheticWorld xBore([](BlockPos p) {
        if (std::abs(p.x) > 80 || p.y <= 0 || p.y >= 3 || p.z != 0) return kStone;
        return 0.0f;
    });
    for (unsigned count = 90; count <= 150; ++count) {
        DirectionalRoomSettings settings{};
        settings.rayCount = count;
        const auto z = measureDirectionalRoom(zBore, {0.5, 2.62, 0.5}, settings);
        const auto x = measureDirectionalRoom(xBore, {0.5, 2.62, 0.5}, settings);
        check(z.valid && x.valid && z.spaceKind == AcousticSpaceKind::Tunnel &&
                  x.spaceKind == AcousticSpaceKind::Tunnel,
              "all directional settings recognize tunnels on both block axes");
    }
    check(longStoneBore.decaySeconds > longDirtBore.decaySeconds,
          "hard-rock bore rings longer than a dirt bore (perimeter loss)");

    // 8. Indoor 6x6x4 rooms: material differentiation (stone > wood > wool) & no echo.
    auto makeBox = [](int halfW, int ceilY, float mat) {
        return SyntheticWorld([=](BlockPos p) {
            if (p.y <= 0 || p.y >= ceilY || std::abs(p.x) >= halfW || std::abs(p.z) >= halfW)
                return mat;
            return 0.0f;
        });
    };
    // Five-by-five-by-five air volume: surface at +/-3 and floor/ceiling at 0/6.
    const auto fiveStone = evalFresh(makeBox(3, 6, kStone));
    const auto fiveWool = evalFresh(makeBox(3, 6, kWool));
    check(fiveStone.valid && fiveWool.valid && allFinite(fiveStone) && allFinite(fiveWool) &&
              fiveStone.reverbAuthorized && fiveStone.decaySeconds > fiveWool.decaySeconds &&
              fiveStone.totalRaysCast <= 400 && fiveWool.totalRaysCast <= 400,
          "5x5x5 stone room is finite, budgeted and rings longer than wool");
    const auto smallStone = evalFresh(makeBox(4, 5, kStone));
    const auto smallWood = evalFresh(makeBox(4, 5, kWood));
    const auto smallWool = evalFresh(makeBox(4, 5, kWool));
    check(smallStone.directional.spaceKind == AcousticSpaceKind::EnclosedRoom &&
              smallWood.directional.spaceKind == AcousticSpaceKind::EnclosedRoom &&
              smallWool.directional.spaceKind == AcousticSpaceKind::EnclosedRoom,
          "small rooms classified as EnclosedRoom");
    check(smallStone.decaySeconds > smallWood.decaySeconds &&
              smallWood.decaySeconds > smallWool.decaySeconds,
          "material absorption orders T60: stone > wood > wool");
    check(smallStone.gainHF > smallWood.gainHF && smallWood.gainHF > smallWool.gainHF,
          "material absorption orders HF brightness: stone > wood > wool");
    check(!smallStone.echoAuthorized && !smallWood.echoAuthorized && !smallWool.echoAuthorized,
          "small 7x7x4 indoor rooms produce zero discrete echo");

    // Large/tall residential interiors: slanted ceiling rays must not leave the room
    // through its walls before reaching a high roof and classify the space as open field.
    const auto tallHouse = evalFresh(makeBox(15, 24, kWood));
    const auto wideHouse = evalFresh(makeBox(24, 12, kWood));
    SyntheticWorld tallOpenPlan([](BlockPos p) {
        if (p.y <= 0) return kWood;
        if (p.y >= 48 && std::abs(p.x) <= 15 && std::abs(p.z) <= 15) return kWood;
        if (p.y < 48) {
            const bool opposingCore =
                (std::abs(p.x) >= 15 && std::abs(p.z) <= 3) ||
                (std::abs(p.z) >= 15 && std::abs(p.x) <= 3);
            const bool oneSidedWings =
                (p.x >= 15 && std::abs(p.z) > 3 && std::abs(p.z) <= 12) ||
                (p.z >= 15 && std::abs(p.x) > 3 && std::abs(p.x) <= 12);
            if (opposingCore || oneSidedWings) return kWood;
        }
        return 0.0f;
    });
    const auto tallOpenHouse = evalFresh(tallOpenPlan);
    std::printf("[room-ctrl] house probes: tall kind=%s ceil=%.2f hits=%u t60=%.2f wet=%.3f; "
                "wide kind=%s ceil=%.2f hits=%u t60=%.2f wet=%.3f; "
                "open-plan wall=%.2f pairs=%u ceil=%.2f hits=%u t60=%.2f wet=%.3f\n",
                spaceKindName(tallHouse.directional.spaceKind),
                tallHouse.directional.ceilingCoverage,
                static_cast<unsigned>(tallHouse.directional.ceilingHits),
                tallHouse.decaySeconds, tallHouse.environmentWet,
                spaceKindName(wideHouse.directional.spaceKind),
                wideHouse.directional.ceilingCoverage,
                static_cast<unsigned>(wideHouse.directional.ceilingHits),
                wideHouse.decaySeconds, wideHouse.environmentWet,
                tallOpenHouse.directional.wallCoverage,
                static_cast<unsigned>(tallOpenHouse.directional.opposingWallPairs),
                tallOpenHouse.directional.ceilingCoverage,
                static_cast<unsigned>(tallOpenHouse.directional.ceilingHits),
                tallOpenHouse.decaySeconds, tallOpenHouse.environmentWet);
    check(tallHouse.reverbAuthorized && tallHouse.decaySeconds > 1.0f &&
              tallHouse.environmentWet > 0.50f,
          "tall enclosed house receives a long, audible reverb tail");
    check(wideHouse.reverbAuthorized && wideHouse.decaySeconds > 0.4f,
          "large footprint house receives a nonzero enclosed-room reverb tail");
    check(tallOpenHouse.directional.wallCoverage >= 0.42f &&
              tallOpenHouse.directional.opposingWallPairs >= 2 &&
              tallOpenHouse.reverbAuthorized && tallOpenHouse.decaySeconds > 0.4f,
          "partially open tall house uses wall-backed upper hits as roof evidence");

    // 9. Medium cave chamber (20x20x12) vs massive cavern (120x120x82,
    // radius 60 m - within the 96 m spherical probe range, so the probe
    // must now SEE the walls instead of declaring open sky like the old
    // 48 m range did).
    const auto medCave = evalFresh(makeBox(10, 12, kStone));
    const auto megaCavern = evalFresh(makeBox(60, 82, kStone));
    check(megaCavern.base.probe.openSky < 0.30f,
          "mega-cavern spherical probe reaches the 60 m walls (96 m range)");
    check(megaCavern.base.probe.enclosure > 0.60f,
          "mega-cavern spherical probe reads the enclosure it is standing in");
    check(megaCavern.directional.spaceKind == AcousticSpaceKind::LargeCavern &&
              megaCavern.directional.wallCoverage == 1.0f &&
              megaCavern.directional.ceilingCoverage == 1.0f,
          "directional horizontal (96m) + ceiling (128m) probes resolve 120x120x82 cavern");
    check(megaCavern.reverbAuthorized && megaCavern.echoAuthorized &&
              megaCavern.decaySeconds > medCave.decaySeconds &&
              medCave.decaySeconds > smallStone.decaySeconds &&
              megaCavern.density > medCave.density &&
              medCave.density > smallStone.density &&
              megaCavern.acoustics.sendGain[3] > 0.5f,
          "room decay and density scale monotonically: small room < medium cave < mega cavern");
    check(canyonSnap.decaySeconds < medCave.decaySeconds &&
              canyonSnap.environmentWet < medCave.environmentWet &&
              shelterSnap.decaySeconds < smallStone.decaySeconds &&
              shelterSnap.environmentWet < smallStone.environmentWet,
          "open canyon and shelter stay drier and shorter than enclosed rooms/caves");

    // 10. Nether scenarios: roofed Nether chamber + vast 140m-ceiling Nether basin.
    const auto netherCave = evalFresh(makeBox(38, 95, kNetherrack));
    check(netherCave.directional.spaceKind == AcousticSpaceKind::LargeCavern &&
              netherCave.reverbAuthorized && netherCave.echoAuthorized,
          "Nether roofed cavern authorizes strong reverb + echo without skylight queries");

    SyntheticWorld netherUltraHigh([](BlockPos p) {
        if (p.y <= 0 || p.y >= 145) return kNetherrack; // ceiling beyond 128m probe!
        if (std::abs(p.x) >= 35 || std::abs(p.z) >= 35) return kNetherrack;
        return 0.0f;
    });
    const auto ultraSnap = evalFresh(netherUltraHigh);
    check(ultraSnap.directional.ceilingHits == 0 &&
              ultraSnap.directional.ceilingUnresolved == 21 &&
              ultraSnap.directional.wallCoverage == 1.0f &&
              ultraSnap.inputAuthorized && ultraSnap.echoAuthorized &&
              ultraSnap.decaySeconds < netherCave.decaySeconds,
          "145m-tall basin keeps ceiling unresolved-beyond-range and grades via walls without cliff");

    // 11. Dynamic block edits (breaking roof & walls, then rebuilding a 1-block shell).
    SyntheticWorld editable([](BlockPos p) {
        if (p.y <= 0) return kStone;
        if (p.y > 0 && p.y <= 7 && std::abs(p.x) <= 6 && std::abs(p.z) <= 6) {
            if (p.y == 7 || std::abs(p.x) == 6 || std::abs(p.z) == 6) return kStone;
        }
        return 0.0f;
    });
    const auto sealed = evalFresh(editable);
    // Punch a wide skylight opening in the roof (y = 7).
    for (int x = -5; x <= 5; ++x)
        for (int z = -5; z <= 5; ++z)
            editable.setOverride({x, 7, z}, 0.0f);
    const auto unroofed = evalFresh(editable);
    check(unroofed.directional.ceilingHits < sealed.directional.ceilingHits &&
              unroofed.decaySeconds < sealed.decaySeconds &&
              unroofed.environmentWet < sealed.environmentWet,
          "removing roof blocks reduces ceiling coverage, decay, and wet immediately");

    // Remove all 4 walls as well -> becomes flat open floor -> zero reverb & echo.
    for (int y = 1; y <= 7; ++y)
        for (int x = -6; x <= 6; ++x)
            for (int z = -6; z <= 6; ++z)
                editable.setOverride({x, y, z}, 0.0f);
    const auto demolished = evalFresh(editable);
    check(!demolished.inputAuthorized && demolished.environmentWet == 0.0f &&
              demolished.decaySeconds == 0.0f,
          "removing remaining walls drops room effects cleanly to zero");

    // Rebuild walls & roof -> enclosed room acoustics return in full.
    editable.clearOverrides();
    const auto rebuilt = evalFresh(editable);
    check(rebuilt.reverbAuthorized &&
              std::abs(rebuilt.decaySeconds - sealed.decaySeconds) < 1.0e-4f &&
              std::abs(rebuilt.environmentWet - sealed.environmentWet) < 1.0e-4f,
          "rebuilding blocks restores exact deterministic enclosed room acoustics");

    // 12. Continuous walkthrough: deep cave -> cave mouth -> overhang -> open plains -> house.
    // Cave: x in [-26, 0], z in [-8, 8], y in [1, 8], open doorway at x = 0 (z in [-5, 5], y in [1, 6]),
    // small overhang x in [1, 4], open plains x in [5, 34], stone house x in [35, 45], z in [-5, 5], y in [1, 5]
    // with doorway at x = 35, z in [-1, 1], y in [1, 3].
    SyntheticWorld worldWalk([](BlockPos p) {
        if (p.y <= 0) return p.x <= 2 ? kStone : kGrass;
        // Cave shell
        if (p.x >= -26 && p.x <= 0 && std::abs(p.z) <= 8 && p.y <= 9) {
            if (p.x == -26 || std::abs(p.z) == 8 || p.y == 9) return kStone;
            if (p.x == 0 && (std::abs(p.z) > 5 || p.y > 6)) return kStone;
            return 0.0f;
        }
        // Entrance rock overhang
        if (p.x >= 1 && p.x <= 4 && std::abs(p.z) <= 6 && p.y == 7) return kStone;
        // Indoor wooden house out across the meadow
        if (p.x >= 55 && p.x <= 65 && std::abs(p.z) <= 5 && p.y <= 5) {
            if (p.x == 55 && std::abs(p.z) <= 1 && p.y <= 3) return 0.0f; // door
            if (p.x == 55 || p.x == 65 || std::abs(p.z) == 5 || p.y == 5) return kWood;
            return 0.0f;
        }
        return 0.0f;
    });

    RoomAcousticController walker;
    double tSec = 10.0;
    const auto deepCave = walker.step(worldWalk, {-14.5, 2.62, 0.5}, 1u, tSec); tSec += 0.5;
    const auto nearMouth = walker.step(worldWalk, {-2.5, 2.62, 0.5}, 1u, tSec); tSec += 0.5;
    const auto atOverhang = walker.step(worldWalk, {2.5, 2.62, 0.5}, 1u, tSec); tSec += 0.5;
    const auto outside1 = walker.step(worldWalk, {10.5, 2.62, 0.5}, 1u, tSec); tSec += 0.5;
    const auto meadow = walker.step(worldWalk, {28.5, 2.62, 0.5}, 1u, tSec); tSec += 0.5;
    // Walk gradually into house
    for (double x = 34.5; x <= 56.5; x += 3.0) {
        const auto s = walker.step(worldWalk, {x, 2.62, 0.5}, 1u, tSec);
        check(s.valid && allFinite(s), "walkthrough intermediate step finite");
        tSec += 0.5;
    }
    const auto insideHouse = walker.step(worldWalk, {60.5, 2.62, 0.5}, 1u, tSec);
    std::printf("[room-ctrl] walkthrough wet: deepCave=%.3f mouth=%.3f overhang=%.3f "
                "outside=%.3f meadow=%.3f house=%.3f\n",
                deepCave.environmentWet, nearMouth.environmentWet, atOverhang.environmentWet,
                outside1.environmentWet, meadow.environmentWet, insideHouse.environmentWet);
    check(deepCave.reverbAuthorized && deepCave.environmentWet > atOverhang.environmentWet &&
              atOverhang.environmentWet >= meadow.environmentWet,
          "cave -> overhang -> meadow smoothly reduces wet");
    check(!meadow.reverbAuthorized && meadow.environmentWet == 0.0f &&
              maxBand(meadow.acoustics) == 0.0f,
          "open meadow reaches zero reverb input cleanly");
    check(insideHouse.reverbAuthorized && insideHouse.environmentWet > 0.30f &&
              insideHouse.decaySeconds < deepCave.decaySeconds,
          "entering wooden house smoothly re-authorizes shorter warm indoor reverb");

    // 12b. Doorway entry latency, measured in metres walked at Bedrock's 4.317 m/s.
    //
    // Walking into a house used to take several steps before any reverb was audible: the
    // envelope faded in from exact zero with a 0.42 s rise on wet and 0.30 s on each send
    // band even though the geometry authorises the room one step inside the door. Measured
    // before the fix, a 15x15 house needed 0.95 s / 4.1 m (~6.8 steps) to reach 90% of the
    // indoor level. A real room's diffuse field is established within a mean free path once
    // you are past the door jamb, so the requirement below is one step.
    {
        SyntheticWorld entry([](BlockPos p) {
            if (p.y <= 0) return kGrass;
            // 15 x 15 interior, 5 high, 3-wide 2-high doorway at x == 41.
            if (p.y >= 1 && p.y <= 6 && p.x >= 41 && p.x <= 55 && std::abs(p.z) <= 7) {
                if (p.x == 41 && std::abs(p.z) <= 1 && p.y <= 2) return 0.0f;
                if (p.x == 41 || p.x == 55 || std::abs(p.z) == 7 || p.y == 6) return kWood;
            }
            return 0.0f;
        });
        RoomAcousticController ctrl;
        constexpr double kWalkSpeed = 4.317;   // Bedrock players walk 4.317 m/s
        constexpr double kTickSec = 0.05;
        constexpr double kCadenceSec = 0.50;   // BedrockRuntime measures every 500 ms
        double t = 500.0;
        double x = 35.0;                       // 6 m outside the doorway plane
        for (double wx = x - 6.0; wx < x; wx += 0.25) { ctrl.step(entry, {wx, 2.62, 0.0}, 1u, t); t += 0.5; }
        double nextMeasure = t;
        double crossedAt = -1.0;
        double ninetyAt = -1.0;
        float settled = 0.0f;
        RoomAcousticSnapshot snap{};
        for (int i = 0; i < 200; ++i) {
            x += kWalkSpeed * kTickSec;
            t += kTickSec;
            if (x >= 41.0 && crossedAt < 0.0) crossedAt = t;
            if (t >= nextMeasure) { snap = ctrl.step(entry, {x, 2.62, 0.0}, 1u, t); nextMeasure = t + kCadenceSec; }
            const float level = maxBand(snap.acoustics) * snap.environmentWet;
            settled = std::max(settled, level);
            if (settled > 0.05f && ninetyAt < 0.0 && level >= 0.9f * settled) ninetyAt = t;
        }
        const double latencySec = (crossedAt > 0.0 && ninetyAt > 0.0) ? (ninetyAt - crossedAt) : 1.0e9;
        const double latencyMetres = latencySec * kWalkSpeed;
        std::printf("[room-ctrl] house entry: 90%% of indoor wet after %.2f s = %.2f m = %.1f steps\n",
                    latencySec, latencyMetres, latencyMetres / 0.6);
        check(crossedAt > 0.0 && ninetyAt > 0.0,
              "walking through a doorway reaches the indoor wet level at all");
        check(latencyMetres <= 1.8,
              "doorway entry reaches 90% of indoor reverb within one step (<= 1.8 m)");
    }

    // 13. Cadence, dimension change, teleport, withdrawal, and invalid/NaN input checks.
    {
        SyntheticWorld cave = makeBox(12, 12, kStone);
        RoomAcousticController ctrl;
        const auto s0 = ctrl.step(cave, {0.5, 2.62, 0.5}, 0x100u, 100.0);
        check(s0.updatedThisStep && s0.reverbAuthorized, "initial cadence tick measures");
        cave.resetCounters();
        const auto s1 = ctrl.step(cave, {0.6, 2.62, 0.5}, 0x100u, 100.20);
        check(!s1.updatedThisStep && cave.raycastCalls == 0,
              "sub-500ms tick reuses cached snapshot with zero game-thread raycasts");
        const auto s2 = ctrl.step(cave, {0.7, 2.62, 0.5}, 0x100u, 100.55);
        check(s2.updatedThisStep && cave.raycastCalls > 0,
              "post-500ms tick triggers fresh world evaluation");

        // Dimension change (region token 0x100 -> 0x200 into open field) resets immediately
        // even inside the 500ms interval.
        const auto sDim = ctrl.step(openField, {0.5, 2.62, 0.5}, 0x200u, 100.60);
        check(sDim.updatedThisStep && !sDim.inputAuthorized && sDim.environmentWet == 0.0f,
              "dimension swap immediately clears stale cave acoustics");

        // Re-enter cave, then test NaN coordinates, null region token, clock regression.
        const auto sRe = ctrl.step(cave, {0.5, 2.62, 0.5}, 0x300u, 110.0);
        check(sRe.reverbAuthorized, "cave re-entry authorizes");
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const auto sNan = ctrl.step(cave, {nan, 2.62, 0.5}, 0x300u, 111.0);
        check(!sNan.valid && !sNan.inputAuthorized && sNan.environmentWet == 0.0f &&
                  maxBand(sNan.acoustics) == 0.0f && sNan.acoustics.echoSendGain == 0.0f,
              "NaN listener coordinates fail closed to exact zero");
        ctrl.step(cave, {0.5, 2.62, 0.5}, 0x300u, 112.0);
        const auto sNullReg = ctrl.step(cave, {0.5, 2.62, 0.5}, 0u, 113.0);
        check(!sNullReg.valid && !sNullReg.inputAuthorized && sNullReg.environmentWet == 0.0f,
              "null region token withdraws permission");
    }

    // 14. High-density ray coverage (>= 20 rays in every direction) & continuous
    //     multi-level jagged underground cave walkthrough (reproduces spzr-log-2.txt:
    //     2-3 block thin cave ceiling separating stacked underground chambers under deep
    //     overworld stone, stair-stepped cave arches, alcoves, and 1x1 stalagmites/pillars).
    static_assert(DirectionalRoomAnalysis::kHorizontalRays >= 20,
                  "horizontal ring must cast >= 20 rays");
    // The upper-horizon ring must be at least as dense as the level wall ring it is
    // cross-referenced against (both 24 now, 15 deg spacing), and still an even count so
    // opposing sectors can be paired into kHorizonAxes.
    static_assert(DirectionalRoomAnalysis::kHorizonRays ==
                      DirectionalRoomAnalysis::kHorizontalRays,
                  "upper-horizon ring must match the level ring's angular density");
    static_assert(DirectionalRoomAnalysis::kHorizonRays % 2 == 0,
                  "upper-horizon ring must have an even sector count for axis pairing");
    static_assert(DirectionalRoomAnalysis::kCeilingRays >= 20,
                  "ceiling dome must cast >= 20 rays");
    static_assert(DirectionalRoomAnalysis::kFloorRays >= 20,
                  "floor dome must cast >= 20 rays");
    {
        RaycastSettings defaultSphere{};
        check(defaultSphere.rayCount >= 20,
              "spherical environment probe casts >= 20 rays");

        SyntheticWorld stackedJaggedCave([](BlockPos p) {
            // Deep underground cave at y = -18 .. -9, separated by ONLY a 2-3 block
            // stone bridge (y = -8 .. -6) from an upper cavern (y = -5 .. +4), with
            // solid overworld rock at y >= +5 up to y = +64.
            if (p.y <= -19) return kStone;
            if (p.y >= 5 && p.y <= 64) return kStone;
            // Jagged undulating cave walls + side alcoves
            const int halfZ = 9 + ((p.x * 3 + 100) % 5) - ((p.y + 20) % 3);
            if (p.x <= -32 || p.x >= 32 || std::abs(p.z) >= halfZ) return kStone;
            // Stair-stepped 2-3 block stone ceiling bridge between lower & upper caves
            const int bridgeLow = -9 + ((std::abs(p.x) + std::abs(p.z)) % 3);
            const int bridgeHigh = bridgeLow + 2; // 3 blocks thick, air immediately above!
            if (p.y >= bridgeLow && p.y <= bridgeHigh) return kStone;
            // Scattered 1x1 cave stalagmites/dripstone pillars inside the lower chamber
            if (p.y >= -18 && p.y <= -12 &&
                ((p.x == -8 && p.z == 2) || (p.x == 0 && p.z == -2) ||
                 (p.x == 7 && p.z == 1) || (p.x == 14 && p.z == -1))) {
                return kStone;
            }
            return 0.0f;
        });

        RoomAcousticController caveWalker;
        double ct = 50.0;
        int caveSteps = 0;
        int caveDropouts = 0;
        float minCaveWet = 1.0f;
        float minCaveBand = 1.0f;
        float maxStepDelta = 0.0f;
        float prevWet = -1.0f;
        for (double cx = -22.5; cx <= 22.5; cx += 1.5) {
            const double cz = 1.5 * std::sin(cx * 0.25);
            const BlockPos eb{static_cast<int>(std::floor(cx)), -16,
                              static_cast<int>(std::floor(cz))};
            if (stackedJaggedCave.occlusion(eb) > 0.0f) continue;
            const auto s = caveWalker.step(stackedJaggedCave, {cx, -16.38, cz}, 0x777u, ct);
            ct += 0.5;
            ++caveSteps;
            check(s.base.raysCast >= 20 && s.totalRaysCast <= 400 && s.spp.rays == 0 &&
                      s.acoustics.environmentRayCount >= 20 &&
                      s.directional.raysCast >= 68,
                  "main probes run within budget without SPP helper");
            if (caveSteps == 1) {
                std::printf("[room-ctrl] cave first step: valid=%d kind=%s auth=%d "
                            "cov=%.2f dirRays=%u total=%u wet=%.3f\n",
                            s.valid ? 1 : 0, spaceKindName(s.directional.spaceKind),
                            s.reverbAuthorized ? 1 : 0,
                            static_cast<double>(s.directional.ceilingCoverage),
                            static_cast<unsigned>(s.directional.raysCast),
                            static_cast<unsigned>(s.totalRaysCast),
                            static_cast<double>(s.environmentWet));
            }
            const float mb = maxBand(s.acoustics);
            if (!s.reverbAuthorized || s.environmentWet < 0.45f || mb < 0.35f ||
                s.directional.ceilingCoverage < 0.55f) {
                ++caveDropouts;
            }
            minCaveWet = std::min(minCaveWet, s.environmentWet);
            minCaveBand = std::min(minCaveBand, mb);
            if (prevWet >= 0.0f) {
                maxStepDelta = std::max(maxStepDelta, std::abs(s.environmentWet - prevWet));
            }
            prevWet = s.environmentWet;
        }
        std::printf("[room-ctrl] stacked jagged cave walk: steps=%d dropouts=%d "
                    "minWet=%.3f minMaxBand=%.3f maxDeltaWet=%.3f\n",
                    caveSteps, caveDropouts, minCaveWet, minCaveBand, maxStepDelta);
        check(caveSteps >= 25 && caveDropouts == 0 && maxStepDelta <= 0.14f,
              "stacked jagged cave with thin bridge & pillars has zero dropouts or abrupt dips");
    }

    static_assert(DirectionalRoomAnalysis::kTotalRays == 200,
                  "directional analysis must use 200 rays");

    // 15. Game-thread ray count, voxel query count, and execution time budget.
    struct BenchCase { const char* name; const SyntheticWorld* world; };
    const SyntheticWorld benchCave = makeBox(12, 12, kStone);
    const SyntheticWorld benchMega = makeBox(60, 82, kStone);
    const BenchCase cases[] = {
        {"open_field", &openField},
        {"canyon", &canyonWorld},
        {"strip_mine", &stripMine},
        {"medium_cave", &benchCave},
        {"mega_cavern", &benchMega},
    };
    for (const auto& bc : cases) {
        bc.world->resetCounters();
        RoomAcousticController ctrl;
        const auto t0 = std::chrono::steady_clock::now();
        constexpr int kRuns = 20;
        for (int i = 0; i < kRuns; ++i) {
            ctrl.reset();
            ctrl.evaluateNow(*bc.world, {0.5, 2.62, 0.5}, 0.5f);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double avgUs =
            std::chrono::duration<double, std::micro>(t1 - t0).count() / kRuns;
        const std::uint64_t avgRays = bc.world->raycastCalls / kRuns;
        const std::uint64_t avgVoxels = bc.world->voxelQueries / kRuns;
        std::printf("[room-ctrl] budget %-12s: raycasts=%3llu voxelChecks=%5llu avgTime=%.1f us (at 2 Hz)\n",
                    bc.name,
                    static_cast<unsigned long long>(avgRays),
                    static_cast<unsigned long long>(avgVoxels),
                    avgUs);
        // Hard upper bounds per 500ms tick (2 Hz) with >=20 rays in every direction:
        // bounded segments, bounded voxel steps, and well under 2 ms game-thread cost
        // (measured ~25..160 us = < 0.03% of one 500 ms evaluation interval).
        check(avgRays >= 122 && avgRays <= 400 && avgVoxels <= 36000 && avgUs < 2000.0,
              "game-thread high-density ray/voxel/time budget stays strictly bounded");
    }

    if (g_failures == 0) {
        std::puts("[room-ctrl] ALL directional geometry, transition, edit, dimension & budget tests PASS");
    }
    return g_failures == 0 ? 0 : 1;
}
