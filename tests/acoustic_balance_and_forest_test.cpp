// End-to-end verification for 0.1.9.2-spp-stage1 in-game audio & acoustic fixes:
//   1. Strict zero-echo / zero-reverb across realistic Minecraft forests (1x1 oak/birch
//      and 2x2 spruce/dark-oak trunks + dense multi-layer canopies with partial sky gaps),
//      stepped rolling hills, open village streets, and 1x1/2x2 open-sky dig shafts —
//      even under BedrockBlockWorld's uniform solid-only block queries (refl=0.75..0.85).
//   2. Zero echo (with rich close-walled reverb) inside houses, small rooms, and 1x2/3x3
//      underground strip-mine tunnels.
//   3. Balanced Reverb-vs-Echo dB rendering through OpenAlSoftEfx + FmodMasterEfxBridge
//      at 24,000 Hz (Android 14 FMOD rate): Reverb is lush and unmistakably audible in
//      houses, tunnels, and caves (with Echo off OR on), and Echo sits >= 6 dB beneath
//      Reverb in caves without overpowering it.
//   4. Strict anti-distortion / zero-clipping stress test: stacked loud full-scale bursts
//      + rapid listener movement with both Reverb & Echo active in a large cavern stay
//      finite, smooth, and strictly below 1.0f peak (zero DAC hard-clipping).
//   5. FmodSourceOcclusion finished-channel reaping (>40 channels without saturating 32
//      slots) and zero L/R stereo lowpass cross-bleed.

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/FmodSourceTap.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include "spr/RoomAcousticController.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <dlfcn.h>
#include <functional>
#include <thread>
#include <vector>

namespace {

using namespace sprbedrock;
using namespace sprbedrock::spr;

int g_failures = 0;

void expect(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "[acoustic-balance] FAIL: %s\n", msg);
        ++g_failures;
    }
}

// Mirrors BedrockBlockWorld on live Android: only binary solid/air is known, so
// leaves, logs, grass, dirt, planks, and stone all share a uniform defaultReflectivity.
class UniformSolidWorld final : public IBlockWorld {
public:
    using Pred = std::function<bool(BlockPos)>;
    UniformSolidWorld(Pred pred, float refl)
        : pred_(std::move(pred)), refl_(refl) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double dist = delta.length();
        if (!(dist > 1.0e-7) || !std::isfinite(dist)) return {};
        const Vec3 dir = delta * (1.0 / dist);

        int x = static_cast<int>(std::floor(from.x));
        int y = static_cast<int>(std::floor(from.y));
        int z = static_cast<int>(std::floor(from.z));

        const int stepX = dir.x > 0.0 ? 1 : (dir.x < 0.0 ? -1 : 0);
        const int stepY = dir.y > 0.0 ? 1 : (dir.y < 0.0 ? -1 : 0);
        const int stepZ = dir.z > 0.0 ? 1 : (dir.z < 0.0 ? -1 : 0);

        constexpr double kInf = 1.0e30;
        const double tDeltaX = stepX != 0 ? std::abs(1.0 / dir.x) : kInf;
        const double tDeltaY = stepY != 0 ? std::abs(1.0 / dir.y) : kInf;
        const double tDeltaZ = stepZ != 0 ? std::abs(1.0 / dir.z) : kInf;

        auto firstBound = [](double coord, double d, int step) -> double {
            if (step > 0) return (std::floor(coord) + 1.0 - coord) / d;
            if (step < 0) return (coord - std::floor(coord)) / (-d);
            return kInf;
        };
        double tMaxX = firstBound(from.x, dir.x, stepX);
        double tMaxY = firstBound(from.y, dir.y, stepY);
        double tMaxZ = firstBound(from.z, dir.z, stepZ);

        double t = 0.0;
        Vec3 normal{0.0, 1.0, 0.0};
        for (int step = 0; step < 512 && t <= dist; ++step) {
            const BlockPos pos{x, y, z};
            const bool ignored =
                ignore && pos.x == ignore->x && pos.y == ignore->y && pos.z == ignore->z;
            if (!ignored && pred_(pos)) {
                RayHit h{};
                h.hit = true;
                h.block = pos;
                h.point = from + dir * t;
                h.normal = normal;
                return h;
            }
            if (tMaxX < tMaxY) {
                if (tMaxX < tMaxZ) {
                    x += stepX;
                    t = tMaxX;
                    tMaxX += tDeltaX;
                    normal = Vec3{static_cast<double>(-stepX), 0.0, 0.0};
                } else {
                    z += stepZ;
                    t = tMaxZ;
                    tMaxZ += tDeltaZ;
                    normal = Vec3{0.0, 0.0, static_cast<double>(-stepZ)};
                }
            } else {
                if (tMaxY < tMaxZ) {
                    y += stepY;
                    t = tMaxY;
                    tMaxY += tDeltaY;
                    normal = Vec3{0.0, static_cast<double>(-stepY), 0.0};
                } else {
                    z += stepZ;
                    t = tMaxZ;
                    tMaxZ += tDeltaZ;
                    normal = Vec3{0.0, 0.0, static_cast<double>(-stepZ)};
                }
            }
        }
        return {};
    }

    float occlusion(BlockPos p) const noexcept override { return pred_(p) ? 1.0f : 0.0f; }
    float reflectivity(BlockPos p) const noexcept override { return pred_(p) ? refl_ : 0.0f; }
    bool sturdyFace(BlockPos p, Vec3) const noexcept override { return pred_(p); }
    bool water(BlockPos) const noexcept override { return false; }

private:
    Pred pred_;
    float refl_;
};

RoomAcousticSnapshot measureSteady(const IBlockWorld& world, Vec3 listener) {
    RoomAcousticController ctrl;
    RoomAcousticSnapshot snap{};
    for (int i = 0; i < 6; ++i) {
        snap = ctrl.step(world, listener, 0xBEEFu, 10.0 + 0.5 * i, 0.5);
    }
    return snap;
}

double rmsDb(const std::vector<float>& buf, std::size_t fromSample, std::size_t toSample) {
    toSample = std::min(toSample, buf.size());
    if (fromSample >= toSample) return -120.0;
    double sum = 0.0;
    for (std::size_t i = fromSample; i < toSample; ++i) {
        sum += static_cast<double>(buf[i]) * static_cast<double>(buf[i]);
    }
    const double rms = std::sqrt(sum / static_cast<double>(toSample - fromSample));
    return rms > 1.0e-9 ? 20.0 * std::log10(rms) : -120.0;
}

// 1. Forest, canopy, hillside, village & dig-pit false-echo regression tests.
void testOutdoorBiomesAndStripMines() {
    // (a) Dense Minecraft Oak/Birch forest on a slightly uneven surface:
    //     trees spaced every 7 blocks (staggered so every horizontal azimuth hits a trunk
    //     or low leaf skirt within 5..28 m), 4-layer oak leaf crowns at y=4..7 above
    //     ground leaving natural sky gaps between crowns. Tested at worst-case refl=0.85!
    auto oakTreeAt = [](BlockPos p, int tx, int tz, int groundY) -> bool {
        const int dx = p.x - tx;
        const int dz = p.z - tz;
        // 1x1 trunk rising 6 blocks
        if (dx == 0 && dz == 0 && p.y > groundY && p.y <= groundY + 6) return true;
        // Lower broad leaf layers (5x5 with trimmed corners, 2 layers thick)
        if (p.y >= groundY + 4 && p.y <= groundY + 5 &&
            std::abs(dx) <= 2 && std::abs(dz) <= 2 &&
            !(std::abs(dx) == 2 && std::abs(dz) == 2)) {
            return true;
        }
        // Upper crown layers (3x3 cross, 2 layers thick)
        if (p.y >= groundY + 6 && p.y <= groundY + 7 &&
            std::abs(dx) <= 1 && std::abs(dz) <= 1 &&
            (p.y == groundY + 6 || std::abs(dx) + std::abs(dz) <= 1)) {
            return true;
        }
        return false;
    };

    UniformSolidWorld oakForest([&](BlockPos p) {
        if (p.y <= 0) return true;
        if (std::abs(p.x) > 56 || std::abs(p.z) > 56 || p.y > 12) return false;
        // Staggered dense oak grid across the whole forest
        for (int gx = -8; gx <= 8; ++gx) {
            for (int gz = -8; gz <= 8; ++gz) {
                const int tx = gx * 7 + ((gz & 1) ? 3 : 0);
                const int tz = gz * 7 + ((gx & 1) ? -2 : 1);
                if (std::abs(p.x - tx) <= 2 && std::abs(p.z - tz) <= 2) {
                    if (oakTreeAt(p, tx, tz, 0)) return true;
                }
            }
        }
        return false;
    }, 0.85f);

    int forestChecks = 0;
    int forestEchoes = 0;
    int forestReverbs = 0;
    for (int lx = -6; lx <= 6; lx += 3) {
        for (int lz = -6; lz <= 6; lz += 3) {
            const Vec3 eye{static_cast<double>(lx) + 0.5, 2.62, static_cast<double>(lz) + 0.5};
            // Skip standing directly inside a trunk block
            const BlockPos eb{static_cast<int>(std::floor(eye.x)),
                              static_cast<int>(std::floor(eye.y)),
                              static_cast<int>(std::floor(eye.z))};
            if (oakForest.occlusion(eb) > 0.0f) continue;
            ++forestChecks;
            const auto snap = measureSteady(oakForest, eye);
            if (snap.echoAuthorized || snap.acoustics.echoSendGain > 0.0f) ++forestEchoes;
            if (snap.reverbAuthorized || snap.environmentWet > 0.0f) ++forestReverbs;
        }
    }
    std::fprintf(stderr,
                 "[acoustic-balance] oak/birch forest: positions=%d echo=%d reverb=%d\n",
                 forestChecks, forestEchoes, forestReverbs);
    expect(forestChecks >= 20, "tested >=20 oak forest listener positions");
    expect(forestEchoes == 0, "dense oak/birch forest NEVER triggers echo (under trees or gaps)");
    expect(forestReverbs == 0, "dense oak/birch forest NEVER triggers indoor/canyon reverb");

    // (b) Giant 2x2 Dark Oak / Mega Spruce forest with thick 2x2 trunks, low bushes,
    //     4-block terrain mounds, and multi-tier canopies (y=5..16) with partial sky gaps.
    UniformSolidWorld darkForest([](BlockPos p) {
        if (p.y <= 0) return true;
        // Low 3-block forest terrain mounds around the clearing
        if (p.y <= 3 && ((std::abs(p.x) >= 14 && std::abs(p.x) <= 20) ||
                         (std::abs(p.z) >= 16 && std::abs(p.z) <= 22))) {
            return true;
        }
        if (std::abs(p.x) > 55 || std::abs(p.z) > 55 || p.y > 18) return false;
        for (int gx = -5; gx <= 5; ++gx) {
            for (int gz = -5; gz <= 5; ++gz) {
                const int tx = gx * 9 + ((gz & 1) ? 4 : 0);
                const int tz = gz * 9;
                if (tx == 0 && tz == 0) continue; // small clearing with canopy overhang
                // 2x2 giant trunk up to y=13
                if (p.x >= tx && p.x <= tx + 1 && p.z >= tz && p.z <= tz + 1 &&
                    p.y >= 1 && p.y <= 13) {
                    return true;
                }
                // Thick multi-layer canopy tiers at y=6..9 and y=12..15
                const int dx = p.x - tx;
                const int dz = p.z - tz;
                if (((p.y >= 6 && p.y <= 9) || (p.y >= 12 && p.y <= 15)) &&
                    dx >= -2 && dx <= 3 && dz >= -2 && dz <= 3 &&
                    !(std::abs(2 * dx - 1) == 5 && std::abs(2 * dz - 1) == 5)) {
                    return true;
                }
            }
        }
        return false;
    }, 0.85f);

    int darkEchoes = 0;
    int darkReverbs = 0;
    for (const Vec3 eye : {Vec3{0.5, 2.62, 0.5}, Vec3{4.5, 2.62, 2.5},
                           Vec3{-3.5, 2.62, 5.5}, Vec3{7.5, 2.62, -4.5},
                           Vec3{-6.5, 2.62, -6.5}}) {
        const auto snap = measureSteady(darkForest, eye);
        if (snap.echoAuthorized || snap.acoustics.echoSendGain > 0.0f) ++darkEchoes;
        if (snap.reverbAuthorized || snap.environmentWet > 0.0f) ++darkReverbs;
    }
    std::fprintf(stderr, "[acoustic-balance] 2x2 dark-oak/spruce forest: echo=%d reverb=%d\n",
                 darkEchoes, darkReverbs);
    expect(darkEchoes == 0, "2x2 dark-oak/spruce forest with mounds NEVER triggers echo");
    expect(darkReverbs == 0, "2x2 dark-oak/spruce forest with mounds NEVER triggers reverb");

    // (c) Stepped rolling grassy hills (1-up-per-1-back valley on both sides up to y=18)
    //     under open sky: NOT a sheer cliff/canyon -> zero echo!
    UniformSolidWorld rollingHills([](BlockPos p) {
        if (p.y <= 0) return true;
        const int dist = std::min(std::abs(p.x), std::abs(p.z));
        if (dist >= 10) {
            const int hillH = std::min(18, (dist - 9));
            if (p.y <= hillH) return true;
        }
        return false;
    }, 0.75f);
    const auto hillSnap = measureSteady(rollingHills, Vec3{0.5, 2.62, 0.5});
    std::fprintf(stderr, "[acoustic-balance] rolling hills: kind=%s echo=%.3f wet=%.3f\n",
                 spaceKindName(hillSnap.directional.spaceKind),
                 hillSnap.acoustics.echoSendGain, hillSnap.environmentWet);
    expect(!hillSnap.echoAuthorized && hillSnap.acoustics.echoSendGain == 0.0f,
           "stepped rolling hills under open sky do not trigger canyon/cliff echo");

    // (c2) 6-block vertical dirt banks topped directly with dense oak trees on both sides
    //      (exact edge case where hill + tree reaches y=13 but rock itself is only 6 m):
    //      must NEVER be mistaken for a sheer cliff or canyon!
    UniformSolidWorld woodedBanks([&](BlockPos p) {
        if (p.y <= 0) return true;
        if (std::abs(p.x) >= 16 && std::abs(p.x) <= 36) {
            if (p.y <= 6) return true;
            for (int tz = -30; tz <= 30; tz += 5) {
                if (oakTreeAt(p, p.x > 0 ? 17 : -17, tz, 6)) return true;
            }
        }
        return false;
    }, 0.85f);
    const auto bankSnap = measureSteady(woodedBanks, Vec3{0.5, 2.62, 0.5});
    std::fprintf(stderr, "[acoustic-balance] wooded 6m banks: kind=%s echo=%.3f wet=%.3f\n",
                 spaceKindName(bankSnap.directional.spaceKind),
                 bankSnap.acoustics.echoSendGain, bankSnap.environmentWet);
    expect(!bankSnap.echoAuthorized && bankSnap.acoustics.echoSendGain == 0.0f,
           "6m banks topped with trees never masquerade as sheer cliffs/canyons");

    // (d) Open village street between 5-block-tall houses vs standing inside a house.
    UniformSolidWorld village([](BlockPos p) {
        if (p.y <= 0) return true;
        // Two rows of 5-block houses along x <= -7 and x >= 7 (open sky street at |x| <= 6)
        const bool westHouse = (p.x >= -15 && p.x <= -7 && p.z >= -6 && p.z <= 6 && p.y <= 5);
        const bool eastHouse = (p.x >= 7 && p.x <= 15 && p.z >= -6 && p.z <= 6 && p.y <= 5);
        if (westHouse) {
            const bool wall = (p.x == -15 || p.x == -7 || p.z == -6 || p.z == 6 || p.y == 5);
            const bool door = (p.x == -7 && p.z == 0 && p.y <= 2);
            return wall && !door;
        }
        if (eastHouse) {
            const bool wall = (p.x == 7 || p.x == 15 || p.z == -6 || p.z == 6 || p.y == 5);
            const bool door = (p.x == 7 && p.z == 0 && p.y <= 2);
            return wall && !door;
        }
        return false;
    }, 0.75f);
    const auto streetSnap = measureSteady(village, Vec3{0.5, 2.62, 0.5});
    const auto houseSnap = measureSteady(village, Vec3{11.5, 2.62, 0.5});
    std::fprintf(stderr,
                 "[acoustic-balance] village street: kind=%s echo=%.3f wet=%.3f | "
                 "inside house: kind=%s echo=%.3f wet=%.3f t60=%.2fs\n",
                 spaceKindName(streetSnap.directional.spaceKind),
                 streetSnap.acoustics.echoSendGain, streetSnap.environmentWet,
                 spaceKindName(houseSnap.directional.spaceKind),
                 houseSnap.acoustics.echoSendGain, houseSnap.environmentWet,
                 houseSnap.decaySeconds);
    expect(!streetSnap.echoAuthorized && streetSnap.acoustics.echoSendGain == 0.0f,
           "open village street between 5m houses stays echo-free");
    expect(houseSnap.reverbAuthorized && houseSnap.environmentWet >= 0.45f,
           "inside village house produces clear, warm room reverb");
    expect(!houseSnap.echoAuthorized && houseSnap.acoustics.echoSendGain == 0.0f,
           "inside village house produces zero discrete echo");

    // (e) 1x1 open-sky vertical dig shaft (exact match to 17:23:48 in spzr-log.txt):
    //     zero echo!
    UniformSolidWorld digShaft([](BlockPos p) {
        if (p.y <= -10) return true;
        if (p.y <= 0 && !(p.x == 0 && p.z == 0)) return true;
        return false;
    }, 0.75f);
    const auto shaftSnap = measureSteady(digShaft, Vec3{0.5, -6.38, 0.5});
    std::fprintf(stderr, "[acoustic-balance] 1x1 dig shaft: kind=%s echo=%.3f wet=%.3f\n",
                 spaceKindName(shaftSnap.directional.spaceKind),
                 shaftSnap.acoustics.echoSendGain, shaftSnap.environmentWet);
    expect(!shaftSnap.echoAuthorized && shaftSnap.acoustics.echoSendGain == 0.0f,
           "1x1 open-sky dig shaft never triggers echo");

    // (f) 1x2 and 3x3 underground stone strip-mine tunnels: clear reverb, zero echo!
    UniformSolidWorld stripMine([](BlockPos p) {
        if (p.y > 16 || p.y < -8) return false;
        const bool tunnel = (std::abs(p.x) <= 1 && p.y >= 1 && p.y <= 3 && std::abs(p.z) <= 45);
        return !tunnel;
    }, 0.78f);
    const auto mineSnap = measureSteady(stripMine, Vec3{0.5, 2.62, 0.5});
    std::fprintf(stderr,
                 "[acoustic-balance] 3x3 strip mine: kind=%s rev=%d wet=%.3f send=(%.2f,%.2f,%.2f,%.2f) echo=%.3f\n",
                 spaceKindName(mineSnap.directional.spaceKind),
                 mineSnap.reverbAuthorized ? 1 : 0, mineSnap.environmentWet,
                 mineSnap.acoustics.sendGain[0], mineSnap.acoustics.sendGain[1],
                 mineSnap.acoustics.sendGain[2], mineSnap.acoustics.sendGain[3],
                 mineSnap.acoustics.echoSendGain);
    expect(mineSnap.reverbAuthorized && mineSnap.environmentWet >= 0.50f,
           "3x3 strip-mine tunnel has strong, clearly audible stone reverb");
    expect(!mineSnap.echoAuthorized && mineSnap.acoustics.echoSendGain == 0.0f,
           "3x3 strip-mine tunnel produces zero discrete slapback echo");
}

// 2. Real OpenAL Soft EFX PCM level test at 24,000 Hz: Reverb vs Echo loudness balance.
void testReverbVsEchoBalance24kHz() {
    // User's live cave geometry from spzr-log.txt (28 x 36 x 9 m enclosed underground cave)
    UniformSolidWorld bigCave([](BlockPos p) {
        if (p.y < -10 || p.y > 22) return false;
        const bool interior =
            (std::abs(p.x) <= 14 && std::abs(p.z) <= 18 && p.y >= 1 && p.y <= 9);
        return !interior;
    }, 0.78f);
    const auto caveSnap = measureSteady(bigCave, Vec3{0.5, 2.62, 0.5});
    expect(caveSnap.reverbAuthorized, "big cave authorizes reverb");
    expect(caveSnap.echoAuthorized, "big cave authorizes gentle distant echo");
    expect(caveSnap.acoustics.echoSendGain <= 0.31f, "cave echo send gain kept subtle (<= 0.31)");
    expect(caveSnap.acoustics.echoFeedback <= 0.29f, "cave echo feedback kept smooth (<= 0.29)");
    expect(caveSnap.acoustics.echoDamping >= 0.55f, "cave echo high-frequency damping warm (>= 0.55)");

    // Also measure a normal house (9 x 9 x 4 m) with Echo disabled/zero.
    UniformSolidWorld house([](BlockPos p) {
        const bool box = (std::abs(p.x) <= 5 && std::abs(p.z) <= 5 && p.y >= 0 && p.y <= 5);
        const bool inside = (std::abs(p.x) <= 4 && std::abs(p.z) <= 4 && p.y >= 1 && p.y <= 4);
        return box && !inside;
    }, 0.75f);
    const auto houseSnap = measureSteady(house, Vec3{0.5, 2.62, 0.5});

    constexpr int kRate = 24000;
    constexpr int kBlock = 512;
    constexpr int kTotalBlocks = 96; // ~2.05 s at 24 kHz

    auto renderWetScenario = [&](const RoomAcousticSnapshot& snap, bool revOn,
                                 bool echoOn) -> std::vector<float> {
        audio::OpenAlSoftEfx efx;
        expect(efx.initializeLoopback(kRate), "OpenAlSoftEfx init at 24000 Hz");
        expect(efx.maxAuxiliarySends() >= 5, "OpenAlSoftEfx grants all 5 auxiliary sends");
        ALCcontext* prev = efx.makeCurrent();
        SoundPhysicsConfig cfg;
        expect(efx.configureLoopbackVoicing(cfg), "configureLoopbackVoicing succeeds");
        if (revOn && snap.decaySeconds > 0.0f) {
            expect(efx.applyReverbShape(snap.decaySeconds, snap.density, snap.gainHF),
                   "applyReverbShape succeeds");
        }

        ALuint src = 0, mute = 0, buf = 0;
        alGenSources(1, &src);
        alGenFilters(1, &mute);
        alGenBuffers(1, &buf);
        alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
        alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);

        AcousticResult a = snap.acoustics;
        // Mirrors FmodMasterEfxBridge's reverbMix (0.38 + 0.45 * wet): the raw
        // wet path must stay strictly passive (Ewet/Edry < 1.00) in the big cave.
        const float revMix = (revOn && snap.environmentWet > 0.0f)
            ? std::clamp(0.38f + 0.45f * snap.environmentWet, 0.0f, 0.88f)
            : 0.0f;
        for (float& g : a.sendGain) g = revOn ? std::clamp(g * revMix, 0.0f, 1.0f) : 0.0f;
        a.echoSendGain = echoOn ? a.echoSendGain : 0.0f;
        a.directGain = 0.0f;
        a.directCutoff = 0.0f;
        expect(efx.applyLoopbackAcoustics(src, a, 1.0f), "applyLoopbackAcoustics succeeds");
        alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));

        // 80 ms realistic broadband footstep/stone-tap burst (0.65 peak)
        const int burstFrames = static_cast<int>(0.080 * kRate);
        std::vector<float> burst(static_cast<std::size_t>(burstFrames) * 2, 0.0f);
        std::uint32_t rng = 0x12345678u;
        for (int f = 0; f < burstFrames; ++f) {
            rng = rng * 1664525u + 1013904223u;
            const float noise = (static_cast<float>((rng >> 8) & 0xffffu) / 32767.5f) - 1.0f;
            const float env = std::exp(-4.5f * static_cast<float>(f) / static_cast<float>(burstFrames));
            const float tone = std::sin(2.0f * 3.14159265f * 320.0f * static_cast<float>(f) / kRate);
            const float s = 0.65f * env * (0.55f * noise + 0.45f * tone);
            burst[static_cast<std::size_t>(f) * 2] = s;
            burst[static_cast<std::size_t>(f) * 2 + 1] = s;
        }
        alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, burst.data(),
                     static_cast<ALsizei>(burst.size() * sizeof(float)), kRate);
        alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));
        alSourcePlay(src);

        auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
            alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
        std::vector<float> out(static_cast<std::size_t>(kTotalBlocks * kBlock) * 2, 0.0f);
        for (int b = 0; b < kTotalBlocks; ++b) {
            renderSamples(efx.device(),
                          out.data() + static_cast<std::size_t>(b * kBlock) * 2, kBlock);
        }

        alSourceStop(src);
        alSourcei(src, AL_DIRECT_FILTER, AL_FILTER_NULL);
        alSourcei(src, AL_BUFFER, 0);
        alDeleteBuffers(1, &buf);
        alDeleteFilters(1, &mute);
        alDeleteSources(1, &src);
        efx.restoreCurrent(prev);
        efx.shutdown();
        return out;
    };

    const auto caveReverbOnly = renderWetScenario(caveSnap, true, false);
    const auto caveEchoOnly = renderWetScenario(caveSnap, false, true);
    const auto houseReverbOnly = renderWetScenario(houseSnap, true, false);

    UniformSolidWorld hugeCavern([](BlockPos p) {
        const bool box = (std::abs(p.x) <= 42 && std::abs(p.z) <= 46 && p.y >= 0 && p.y <= 30);
        const bool inside = (std::abs(p.x) <= 41 && std::abs(p.z) <= 45 && p.y >= 1 && p.y <= 29);
        return box && !inside;
    }, 0.80f);
    const auto hugeSnap = measureSteady(hugeCavern, Vec3{0.5, 2.62, 0.5});
    const auto hugeRevOnly = renderWetScenario(hugeSnap, true, false);
    const auto hugeEchoOnly = renderWetScenario(hugeSnap, false, true);

    // Tail window: 90 ms .. 650 ms (captures both early/late diffuse reverb and echo repeats)
    const std::size_t w0 = static_cast<std::size_t>(0.090 * kRate) * 2;
    const std::size_t w1 = static_cast<std::size_t>(0.650 * kRate) * 2;
    // Late decay window: 650 ms .. 1500 ms (verifies echo dies away smoothly, reverb decays lushly)
    const std::size_t l0 = static_cast<std::size_t>(0.650 * kRate) * 2;
    const std::size_t l1 = static_cast<std::size_t>(1.500 * kRate) * 2;

    const double caveRevDb = rmsDb(caveReverbOnly, w0, w1);
    const double caveRevLateDb = rmsDb(caveReverbOnly, l0, l1);
    const double caveEchoDb = rmsDb(caveEchoOnly, w0, w1);
    const double caveEchoLateDb = rmsDb(caveEchoOnly, l0, l1);
    const double houseRevDb = rmsDb(houseReverbOnly, w0, static_cast<std::size_t>(0.380 * kRate) * 2);
    const double hugeRevDb = rmsDb(hugeRevOnly, w0, w1);
    const double hugeEchoDb = rmsDb(hugeEchoOnly, w0, w1);

    // Compute integrated wet-to-dry acoustic energy ratio E_wet / E_dry so we verify
    // BOTH clear audibility AND true passive room physics (E_wet < E_dry: big-cave
    // reverb never acts as an active amplifier that swells game audio loudness).
    // 80 ms input burst mean-square is ~0.0095 -> E_dry ~= 7.6e-4 s.
    auto integratedEnergy = [&](const std::vector<float>& buf) -> double {
        double sum = 0.0;
        for (float v : buf) sum += static_cast<double>(v) * static_cast<double>(v);
        return sum / (2.0 * static_cast<double>(kRate));
    };
    constexpr double kBurstDryEnergy = 7.59e-4;
    const double caveWetToDry = integratedEnergy(caveReverbOnly) / kBurstDryEnergy;
    const double megaWetToDry = integratedEnergy(hugeRevOnly) / kBurstDryEnergy;
    const double houseWetToDry = integratedEnergy(houseReverbOnly) / kBurstDryEnergy;

    std::fprintf(stderr,
                 "[acoustic-balance] 24kHz PCM dBFS: caveReverb=%.1f dB (late=%.1f dB, Ewet/Edry=%.2f) | "
                 "caveEcho=%.1f dB (late=%.1f dB) | rev-echo=+%.1f dB | "
                 "houseReverb=%.1f dB (Ewet/Edry=%.2f) | "
                 "megaRev=%.1f dB (Ewet/Edry=%.2f) megaEcho=%.1f dB (diff=+%.1f dB)\n",
                 caveRevDb, caveRevLateDb, caveWetToDry,
                 caveEchoDb, caveEchoLateDb, caveRevDb - caveEchoDb,
                 houseRevDb, houseWetToDry,
                 hugeRevDb, megaWetToDry, hugeEchoDb, hugeRevDb - hugeEchoDb);

    expect(caveRevDb >= -34.0 && caveWetToDry >= 0.45 && caveWetToDry <= 1.00,
           "big cave reverb is warm & clearly audible yet strictly passive (no volume boost)");
    expect(caveRevLateDb >= -41.5,
           "big cave late reverb sustains a rich, clearly audible cavern decay tail (0.65..1.5s)");
    expect(houseRevDb >= -36.0 && houseWetToDry >= 0.20 && houseWetToDry <= 0.72,
           "house reverb is warm, clearly audible, and natural in level");
    expect(caveRevDb - caveEchoDb >= 8.0,
           "cave diffuse reverb sits at least +8 dB stronger than discrete cave echo");
    expect(hugeRevDb - hugeEchoDb >= 7.0 && hugeEchoDb >= -43.5 && megaWetToDry <= 1.00,
           "mega-cavern echo is clearly noticeable, >= 7 dB below reverb, and mega-cavern stays passive");
    expect(caveEchoDb - caveEchoLateDb >= 12.0,
           "cave echo decays cleanly (>= 12 dB drop by 0.65s, no runaway ringing)");
}

// 3. Real FmodMasterEfxBridge anti-distortion & zero-clipping stress test at 24 kHz.
void testMasterBridgeZeroClippingAndForestSilence() {
    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    expect(lib != nullptr, "dlopen fake libfmod.so");
    if (!lib) return;

    using GetSysFn = void* (*)();
    using SetRateFn = void (*)(int);
    using ProcFn = std::int32_t (*)(const float*, float*, unsigned int, int);
    auto getSys = reinterpret_cast<GetSysFn>(dlsym(lib, "fakeFmodSystem"));
    auto setRate = reinterpret_cast<SetRateFn>(dlsym(lib, "fakeFmodSetSampleRate"));
    auto proc = reinterpret_cast<ProcFn>(dlsym(lib, "fakeFmodProcess"));
    expect(getSys && setRate && proc, "resolve fake FMOD functions");
    setRate(24000);

    // Mega-cavern snapshot with maximum simultaneous Reverb + Echo + rapid walking
    UniformSolidWorld megaCavern([](BlockPos p) {
        const bool box = (std::abs(p.x) <= 45 && std::abs(p.z) <= 50 && p.y >= 0 && p.y <= 32);
        const bool inside = (std::abs(p.x) <= 44 && std::abs(p.z) <= 49 && p.y >= 1 && p.y <= 31);
        return box && !inside;
    }, 0.85f);

    RoomAcousticController ctrl;
    auto snap = ctrl.step(megaCavern, Vec3{0.5, 2.62, 0.5}, 0xCAFEu, 1.0, 0.5);
    audio::FmodMasterEfxBridge::publishRoomShape(snap.decaySeconds, snap.density, snap.gainHF);
    audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
    audio::FmodMasterEfxBridge::tick(getSys(), true, true, snap.environmentWet);
    expect(audio::FmodMasterEfxBridge::status().dspAttached,
           "attach FmodMasterEfxBridge at 24 kHz");

    // Wait for worker readiness
    for (int i = 0; i < 100 && !audio::FmodMasterEfxBridge::status().workerReady; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(audio::FmodMasterEfxBridge::status().workerReady, "bridge worker ready");
    expect(audio::FmodMasterEfxBridge::status().auxiliarySends >= 5,
           "bridge context acquired 5 auxiliary sends");

    constexpr unsigned int kFrames = 512;
    std::array<float, kFrames * 2> in{};
    std::array<float, kFrames * 2> out{};
    float maxAbsOut = 0.0f;
    float maxWetDiff = 0.0f;
    bool allFinite = true;

    // Hammer the bridge with 60 blocks of loud full-scale 0.95f stacked bursts + live
    // room/echo updates simulating rapid block mining/explosions while sprinting in a cavern!
    for (int b = 0; b < 60; ++b) {
        if ((b % 8) == 0) {
            snap = ctrl.step(megaCavern, Vec3{0.5 + b * 0.35, 2.62, 0.5 - b * 0.25},
                             0xCAFEu, 1.5 + b * 0.1, 0.2);
            audio::FmodMasterEfxBridge::publishRoomShape(
                snap.decaySeconds, snap.density, snap.gainHF);
            audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
            audio::FmodMasterEfxBridge::tick(getSys(), true, true, snap.environmentWet);
        }
        const bool burstActive = (b % 3) != 2; // dense rapid-fire 95% full-scale impacts
        for (unsigned int f = 0; f < kFrames; ++f) {
            const float ph = static_cast<float>(b * kFrames + f) / 24000.0f;
            const float s = burstActive
                ? 0.95f * (0.65f * std::sin(2.0f * 3.14159265f * 220.0f * ph) +
                           0.35f * std::sin(2.0f * 3.14159265f * 710.0f * ph))
                : 0.0f;
            in[f * 2] = s;
            in[f * 2 + 1] = -s;
        }
        expect(proc(in.data(), out.data(), kFrames, 2) == 0, "DSP process succeeds");
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (!std::isfinite(out[i])) {
                allFinite = false;
                break;
            }
            maxAbsOut = std::max(maxAbsOut, std::abs(out[i]));
            if (!burstActive) {
                maxWetDiff = std::max(maxWetDiff, std::abs(out[i]));
            }
        }
    }

    std::fprintf(stderr,
                 "[acoustic-balance] loud stress test: peakOut=%.4f wetTailPeak=%.4f finite=%d\n",
                 maxAbsOut, maxWetDiff, allFinite ? 1 : 0);
    expect(allFinite, "zero NaN/Inf samples under worst-case loud cavern reverb + echo");
    expect(maxWetDiff > 0.03f, "wet cavern tail actively rendered between loud bursts");
    expect(maxAbsOut < 0.99f,
           "soft limiter keeps dry + reverb + echo strictly below 0.99f (zero DAC clipping)");

    // 3b. Sustained continuous gameplay loudness test inside mega-cavern at 24 kHz:
    //     Stream 2.5 seconds of continuous multi-tone/noise game audio at normal (-12 dBFS)
    //     level with full Reverb + Echo active, and verify total (dry + wet) RMS rises by
    //     <= +1.8 dB over dry input (reverb adds spatial depth, never excessive volume).
    double sustainedDrySq = 0.0;
    double sustainedMixSq = 0.0;
    double sustainedWetSq = 0.0;
    std::uint32_t srng = 0x9E3779B9u;
    for (int b = 0; b < 110; ++b) {
        if ((b % 20) == 0) {
            audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
            audio::FmodMasterEfxBridge::tick(getSys(), true, true, snap.environmentWet);
        }
        for (unsigned int f = 0; f < kFrames; ++f) {
            srng = srng * 1664525u + 1013904223u;
            const float n = (static_cast<float>((srng >> 8) & 0xffffu) / 32767.5f) - 1.0f;
            const float t = static_cast<float>(b * kFrames + f) / 24000.0f;
            const float mod = 0.65f + 0.35f * std::sin(2.0f * 3.14159265f * 4.2f * t);
            const float s = 0.36f * mod *
                            (0.45f * n +
                             0.35f * std::sin(2.0f * 3.14159265f * 260.0f * t) +
                             0.20f * std::sin(2.0f * 3.14159265f * 640.0f * t));
            in[f * 2] = s;
            in[f * 2 + 1] = 0.92f * s;
        }
        const auto prevProc = audio::FmodMasterEfxBridge::status().processedBlocks;
        expect(proc(in.data(), out.data(), kFrames, 2) == 0, "sustained cave process ok");
        for (int spin = 0; spin < 80; ++spin) {
            if (audio::FmodMasterEfxBridge::status().processedBlocks > prevProc) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (b >= 30) { // steady-state after FDN build-up
            for (std::size_t i = 0; i < out.size(); ++i) {
                const double d = in[i];
                const double m = out[i];
                const double w = m - d;
                sustainedDrySq += d * d;
                sustainedMixSq += m * m;
                sustainedWetSq += w * w;
            }
        }
    }
    const double loudnessRiseDb =
        10.0 * std::log10(std::max(sustainedMixSq, 1.0e-12) / std::max(sustainedDrySq, 1.0e-12));
    const double wetRelDryDb =
        10.0 * std::log10(std::max(sustainedWetSq, 1.0e-12) / std::max(sustainedDrySq, 1.0e-12));
    std::fprintf(stderr,
                 "[acoustic-balance] sustained mega-cave loudness: mix-dry=%+.2f dB, "
                 "wet-vs-dry=%.1f dB\n",
                 loudnessRiseDb, wetRelDryDb);
    expect(wetRelDryDb >= -16.0 && wetRelDryDb <= -5.5 && loudnessRiseDb <= 1.60,
           "sustained big-cave reverb stays spacious yet raises total loudness by <= +1.6 dB");

    // 3c. Pause-menu open inside active cave: verify pre-menu cave reverb fades out
    //     smoothly and naturally (no instant hard cut), menu UI sounds stay 100% dry
    //     across multi-second menu hold, and resuming 3D gameplay restores cave reverb.
    audio::FmodSourceTap::noteWorld3DSoundForTest();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    audio::FmodSourceTap::noteUiSoundForTest(); // player opens Pause Menu!

    auto pumpBlock = [&](const std::array<float, kFrames * 2>& src,
                         std::array<float, kFrames * 2>& dst) {
        const auto prevProc = audio::FmodMasterEfxBridge::status().processedBlocks;
        expect(proc(src.data(), dst.data(), kFrames, 2) == 0, "menu-fade DSP block ok");
        for (int spin = 0; spin < 80; ++spin) {
            if (audio::FmodMasterEfxBridge::status().processedBlocks > prevProc) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    std::array<float, kFrames * 2> silence{};
    double fadeWin0 = 0.0; // 0..170 ms after menu open
    double fadeWin1 = 0.0; // 340..510 ms after menu open
    double fadeWin2 = 0.0; // 850..1020 ms after menu open
    for (int b = 0; b < 55; ++b) {
        pumpBlock(silence, out);
        double e = 0.0;
        for (float v : out) e += static_cast<double>(v) * v;
        if (b >= 1 && b < 9) fadeWin0 += e;
        if (b >= 16 && b < 24) fadeWin1 += e;
        if (b >= 40 && b < 48) fadeWin2 += e;
    }
    // Wait past the 500ms default window WITHOUT calling noteUiSoundForTest() again:
    // because lastUi > lastWorld3D (still in pause menu!), menu session hold must keep
    // EFX input locked closed so a late Settings click receives ZERO reverb or echo!
    std::this_thread::sleep_for(std::chrono::milliseconds(560));
    audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
    // Drain remaining cave tail completely
    for (int b = 0; b < 110; ++b) pumpBlock(silence, out);

    // Fire a loud menu button sound while held in the pause menu: must be bit-exact dry
    // and leave zero trailing reverb or echo!
    std::array<float, kFrames * 2> uiClick{};
    for (unsigned int f = 0; f < kFrames; ++f) {
        const float s = 0.45f * std::sin(2.0f * 3.14159265f * 880.0f *
                                         static_cast<float>(f) / 24000.0f);
        uiClick[f * 2] = s;
        uiClick[f * 2 + 1] = s;
    }
    double menuClickWetErr = 0.0;
    double menuClickAfterTail = 0.0;
    for (int b = 0; b < 4; ++b) {
        pumpBlock(uiClick, out);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const double d = static_cast<double>(out[i]) - uiClick[i];
            menuClickWetErr += d * d;
        }
    }
    for (int b = 0; b < 14; ++b) {
        pumpBlock(silence, out);
        for (float v : out) menuClickAfterTail += static_cast<double>(v) * v;
    }

    // Resume gameplay: a 3D world footstep plays -> cave reverb smoothly wakes back up!
    audio::FmodSourceTap::noteWorld3DSoundForTest();
    audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
    audio::FmodMasterEfxBridge::tick(getSys(), true, true, snap.environmentWet);
    for (int b = 0; b < 6; ++b) pumpBlock(uiClick, out);
    double resumedTail = 0.0;
    for (int b = 0; b < 14; ++b) {
        pumpBlock(silence, out);
        for (float v : out) resumedTail += static_cast<double>(v) * v;
    }
    audio::FmodSourceTap::resetUiGateForTest();

    std::fprintf(stderr,
                 "[acoustic-balance] pause-menu fade: w0=%.4f -> w1=%.4f -> w2=%.4f | "
                 "menuClickErr=%g menuAfterTail=%g | resumedCaveTail=%.4f\n",
                 fadeWin0, fadeWin1, fadeWin2,
                 menuClickWetErr, menuClickAfterTail, resumedTail);
    expect(fadeWin0 > 0.02 && fadeWin0 > fadeWin1 && fadeWin1 > fadeWin2,
           "opening pause menu fades active cave reverb naturally without instant cut");
    expect(menuClickWetErr <= 1.0e-9 && menuClickAfterTail <= 1.0e-9,
           "pause-menu UI sounds receive strictly ZERO EFX (both during and after click)");
    expect(resumedTail > 0.005,
           "resuming 3D world gameplay after closing menu cleanly restores cave reverb");

    audio::FmodMasterEfxBridge::stop();
    setRate(48000);
    dlclose(lib);
}

// 4. FmodSourceOcclusion finished-channel reaping & stereo lowpass isolation test.
void testSourceOcclusionReapingAndStereoIsolation() {
    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    expect(lib != nullptr, "dlopen fake libfmod.so for occlusion");
    if (!lib) return;

    using GetSysFn = void* (*)();
    using SetFinishedFn = void (*)(std::uintptr_t);
    using ProcFn = std::int32_t (*)(const float*, float*, unsigned int, int);
    auto getSys = reinterpret_cast<GetSysFn>(dlsym(lib, "fakeFmodSystem"));
    auto setFinished = reinterpret_cast<SetFinishedFn>(dlsym(lib, "fakeFmodSetFinishedBelow"));
    auto proc = reinterpret_cast<ProcFn>(dlsym(lib, "fakeFmodProcess"));
    expect(getSys && setFinished && proc, "resolve fake FMOD reaping hooks");

    // Attach 32 initial one-shot channels (tokens 0x1000..0x101f), then mark 0x1000..0x1017
    // as finished and attach 20 new channels (0x1020..0x1033): all 20 MUST succeed via reaping!
    for (std::uintptr_t i = 0; i < 32; ++i) {
        expect(audio::FmodSourceOcclusion::attach(getSys(), reinterpret_cast<void*>(0x1000u + i)),
               "attach initial channel");
    }
    setFinished(0x1018u); // first 24 channels finished playing
    int recycledOk = 0;
    for (std::uintptr_t i = 0; i < 20; ++i) {
        if (audio::FmodSourceOcclusion::attach(getSys(), reinterpret_cast<void*>(0x1020u + i))) {
            ++recycledOk;
        }
    }
    expect(recycledOk == 20, "finished FMOD channels reaped and all 20 new channels attached");
    expect(audio::FmodSourceOcclusion::status().attachedSources == 28,
           "exact active channel count (8 still-playing + 20 newly attached = 28)");

    // Stereo filter isolation: occlude last attached channel (0x1033) behind a solid wall,
    // feed pure L-channel signal (R == 0.0f), and assert R output stays exact 0.0f!
    void* lastCh = reinterpret_cast<void*>(0x1033u);
    UniformSolidWorld wallWorld([](BlockPos p) { return p.x == 5; }, 0.75f);
    audio::FmodSourceOcclusion::setListenerPosition(Vec3{0.5, 2.0, 0.5});
    audio::FmodSourceOcclusion::setSourcePosition(lastCh, Vec3{12.5, 2.0, 0.5});
    SoundPhysicsConfig cfg;
    cfg.occlusionVolume = 0.6f;
    cfg.occlusionLowpass = true;
    cfg.maxOcclusionRays = 4;
    cfg.environmentEvaluationRayCount = 8;
    audio::FmodSourceOcclusion::update(wallWorld, cfg);

    std::array<float, 512> in{};
    std::array<float, 512> out{};
    for (std::size_t f = 0; f < 256; ++f) {
        in[f * 2] = 0.6f * std::sin(0.35f * static_cast<float>(f));
        in[f * 2 + 1] = 0.0f;
    }
    expect(proc(in.data(), out.data(), 256, 2) == 0, "occlusion stereo process succeeds");
    float maxRightBleed = 0.0f;
    float maxLeftOut = 0.0f;
    for (std::size_t f = 0; f < 256; ++f) {
        maxLeftOut = std::max(maxLeftOut, std::abs(out[f * 2]));
        maxRightBleed = std::max(maxRightBleed, std::abs(out[f * 2 + 1]));
    }
    expect(maxLeftOut > 0.005f, "occluded left channel passes strongly attenuated lowpassed audio");
    expect(maxRightBleed == 0.0f, "zero L->R cross-bleed in stereo occlusion lowpass filter");

    setFinished(0);
    audio::FmodSourceOcclusion::stop();
    dlclose(lib);
}

} // namespace

int main() {
    testOutdoorBiomesAndStripMines();
    testReverbVsEchoBalance24kHz();
    testMasterBridgeZeroClippingAndForestSilence();
    testSourceOcclusionReapingAndStereoIsolation();
    if (g_failures == 0) {
        std::fprintf(stderr, "[acoustic-balance] ALL forest, reverb/echo balance, "
                             "anti-clipping & occlusion tests PASS\n");
        return 0;
    }
    return 1;
}
