// Comprehensive end-to-end verification of ALL SPZR occlusion modes and 3D Doppler
// at the real Android 24 kHz FMOD sample rate:
//   1. All 8 independent & combined toggles: Occlusion master, Sound Occlusion,
//      Occlusion Lowpass (2-pole -12 dB/oct filter with zero HF dry bleed), and
//      standalone Occlusion Volume EFX module.
//   2. Real voxel geometry: clear sightlines (bit-exact unity), non-full glass/leaves,
//      open doorway diffraction, progressive 1 / 2 / 3 / 5 stone walls, ceiling/floor
//      separation, Bedrock 1.62 m ear height inside a 2-block mine tunnel, stair/door
//      listener-cell immunity, underwater muffling, 5.1 surround filtering, click-free
//      first-sample snap & wall-crossing ramps, and 24-channel same-tick burst adoption.
//   3. Physical 3D Doppler Effect: moving-source arrow/minecart flyby (approach > 1,
//      smooth closest-approach crossing, recede < 1, verified on resampled 440 Hz PCM),
//      moving-listener sprinting/minecart/falling/elytra pass-by, finite-difference
//      velocity for zero-vel Bedrock sources + idle decay, 20 Hz stepped physics
//      anti-jitter smoothing, stationary & perpendicular exact unity, capsule
//      self-footstep/hand immunity while sprint-jumping, teleport spike immunity,
//      custom random basePitch + dynamic game pitch tracking, paused-channel holdoff,
//      Doppler-only mode, combined Occlusion+Doppler mode, and exact toggle-off restore.

#include "audio/DopplerMath.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/HrtfSpatializer.hpp"
#include "audio/FmodSourceTap.hpp"
#include "bedrock/FeatureState.hpp"
#include "spr/AcousticEvaluator.hpp"
#include "spr/SoundPhysicsConfig.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <vector>

namespace {

using namespace sprbedrock;
using spr::BlockPos;
using spr::OcclusionModeFlags;
using spr::RayHit;
using spr::SoundInput;
using spr::SoundPhysicsConfig;
using spr::Vec3;

constexpr double kPi = 3.14159265358979323846;
constexpr int kAndroidRate = 24000;
constexpr unsigned int kMixBlock = 512;

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* msg) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

struct VoxelWorld final : spr::IBlockWorld {
    std::function<float(BlockPos)> occFn;
    std::function<bool(BlockPos)> sturdyFn;
    std::function<bool(BlockPos)> waterFn;

    explicit VoxelWorld(std::function<float(BlockPos)> occ,
                        std::function<bool(BlockPos)> sturdy = nullptr,
                        std::function<bool(BlockPos)> inWater = nullptr)
        : occFn(std::move(occ)),
          sturdyFn(std::move(sturdy)),
          waterFn(std::move(inWater)) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        RayHit miss{};
        miss.point = to;
        const Vec3 d = to - from;
        BlockPos cell{static_cast<int>(std::floor(from.x)),
                      static_cast<int>(std::floor(from.y)),
                      static_cast<int>(std::floor(from.z))};
        const int sx = (d.x > 0.0) - (d.x < 0.0);
        const int sy = (d.y > 0.0) - (d.y < 0.0);
        const int sz = (d.z > 0.0) - (d.z < 0.0);
        constexpr double kInf = 1.0e30;
        const double tdx = std::abs(d.x) > 1.0e-9 ? std::abs(1.0 / d.x) : kInf;
        const double tdy = std::abs(d.y) > 1.0e-9 ? std::abs(1.0 / d.y) : kInf;
        const double tdz = std::abs(d.z) > 1.0e-9 ? std::abs(1.0 / d.z) : kInf;
        double tmx = sx > 0 ? (std::floor(from.x) + 1.0 - from.x) * tdx
                   : sx < 0 ? (from.x - std::floor(from.x)) * tdx : kInf;
        double tmy = sy > 0 ? (std::floor(from.y) + 1.0 - from.y) * tdy
                   : sy < 0 ? (from.y - std::floor(from.y)) * tdy : kInf;
        double tmz = sz > 0 ? (std::floor(from.z) + 1.0 - from.z) * tdz
                   : sz < 0 ? (from.z - std::floor(from.z)) * tdz : kInf;
        double t = 0.0;
        Vec3 normal{};
        for (int step = 0; step < 1024 && t <= 1.0; ++step) {
            const bool ignored = ignore && cell.x == ignore->x &&
                                 cell.y == ignore->y && cell.z == ignore->z;
            if (!ignored && occFn && occFn(cell) > 0.0f) {
                if (normal.lengthSquared() < 1.0e-9) normal = {-1.0, 0.0, 0.0};
                return {true, from + d * std::clamp(t, 0.0, 1.0), normal, cell};
            }
            if (tmx <= tmy && tmx <= tmz) {
                t = tmx; tmx += tdx; cell.x += sx;
                normal = {static_cast<double>(-sx), 0.0, 0.0};
            } else if (tmy <= tmz) {
                t = tmy; tmy += tdy; cell.y += sy;
                normal = {0.0, static_cast<double>(-sy), 0.0};
            } else {
                t = tmz; tmz += tdz; cell.z += sz;
                normal = {0.0, 0.0, static_cast<double>(-sz)};
            }
        }
        return miss;
    }

    float occlusion(BlockPos p) const noexcept override {
        return occFn ? occFn(p) : 0.0f;
    }
    float reflectivity(BlockPos p) const noexcept override {
        return occlusion(p) > 0.0f ? 0.75f : 0.0f;
    }
    bool sturdyFace(BlockPos p, Vec3) const noexcept override {
        return sturdyFn ? sturdyFn(p) : (occlusion(p) >= 1.0f);
    }
    bool water(BlockPos p) const noexcept override {
        return waterFn ? waterFn(p) : false;
    }
};

struct VisibleRayWorld final : spr::IBlockWorld {
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        if (ignore == nullptr) return {};
        (void)to;
        return {true, from + Vec3{4.0, 3.0, 2.0}, {0.0, 1.0, 0.0}, {100, 100, 100}};
    }
    float occlusion(BlockPos) const noexcept override { return 0.0f; }
    float reflectivity(BlockPos) const noexcept override { return 0.8f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};

struct FakeFmodApi {
    void* lib = nullptr;
    void* (*system)() = nullptr;
    void (*setSampleRate)(int) = nullptr;
    void (*setFinishedBelow)(std::uintptr_t) = nullptr;
    std::int32_t (*processChannel)(void*, const float*, float*, unsigned int, int) = nullptr;
    void (*setChannelPitch)(void*, float) = nullptr;
    float (*getChannelPitch)(void*) = nullptr;
    std::uint32_t (*getSetPitchCalls)(void*) = nullptr;
    void (*setChannelPaused)(void*, bool) = nullptr;
    void (*setChannel3D)(void*, float, float, float, float, float, float) = nullptr;
    void (*resetChannels)() = nullptr;

    bool open() {
        lib = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return false;
        system = reinterpret_cast<decltype(system)>(dlsym(lib, "fakeFmodSystem"));
        setSampleRate = reinterpret_cast<decltype(setSampleRate)>(dlsym(lib, "fakeFmodSetSampleRate"));
        setFinishedBelow = reinterpret_cast<decltype(setFinishedBelow)>(dlsym(lib, "fakeFmodSetFinishedBelow"));
        processChannel = reinterpret_cast<decltype(processChannel)>(dlsym(lib, "fakeFmodProcessChannel"));
        setChannelPitch = reinterpret_cast<decltype(setChannelPitch)>(dlsym(lib, "fakeFmodSetChannelPitch"));
        getChannelPitch = reinterpret_cast<decltype(getChannelPitch)>(dlsym(lib, "fakeFmodGetChannelPitch"));
        getSetPitchCalls = reinterpret_cast<decltype(getSetPitchCalls)>(dlsym(lib, "fakeFmodGetSetPitchCalls"));
        setChannelPaused = reinterpret_cast<decltype(setChannelPaused)>(dlsym(lib, "fakeFmodSetChannelPaused"));
        setChannel3D = reinterpret_cast<decltype(setChannel3D)>(dlsym(lib, "fakeFmodSetChannel3D"));
        resetChannels = reinterpret_cast<decltype(resetChannels)>(dlsym(lib, "fakeFmodResetChannels"));
        return system && setSampleRate && setFinishedBelow && processChannel &&
               setChannelPitch && getChannelPitch && getSetPitchCalls &&
               setChannelPaused && setChannel3D && resetChannels;
    }

    ~FakeFmodApi() {
        if (lib) {
            if (resetChannels) resetChannels();
            if (setSampleRate) setSampleRate(48000);
            dlclose(lib);
        }
    }
};

struct DualToneResponse {
    double lowGain = 0.0;   // steady-state amplitude ratio at 220 Hz
    double highGain = 0.0;  // steady-state amplitude ratio at 5200 Hz
    float maxBitDiff = 0.0f;
};

// Measures exact 220 Hz bass gain and 5200 Hz treble gain via orthogonal sine/cosine
// DFT correlation after settling across 3 x 512-frame 24 kHz mix blocks.
DualToneResponse measureChannelResponse(FakeFmodApi& fmod, void* ch,
                                        const spr::IBlockWorld& world,
                                        bool occlusionCard, bool soundOcc,
                                        bool lowpass, bool occVol,
                                        Vec3 listener, Vec3 source) {
    auto& fs = bedrock::FeatureState::instance();
    fs.setOcclusion(occlusionCard);
    fs.setSoundOcclusion(soundOcc);
    fs.setOcclusionLowpass(lowpass);
    fs.setOcclusionVolume(occVol);
    const auto snap = fs.get();
    const SoundPhysicsConfig cfg = fs.applyTo(SoundPhysicsConfig{});

    audio::FmodSourceOcclusion::setListenerPosition(listener);
    audio::FmodSourceOcclusion::setSourcePosition(ch, source);
    audio::FmodSourceOcclusion::update(world, cfg, snap.occlusionModes());

    constexpr double kLowHz = 220.0;
    constexpr double kHighHz = 5200.0;
    constexpr float kToneAmp = 0.35f;
    // Occlusion targets are slewed on the mixer thread (75-115 ms) rather than snapped,
    // so the measurement must run past the settle point or it captures the ramp itself.
    // Each case here re-targets an already-attached channel from its previous value, so
    // the settle distance differs per mode (a volume-only change is a small gain step, a
    // full open transition starts at the deepest state). 120 blocks of 512 frames at
    // 24 kHz = 2.56 s, over 20x the slowest tau, allowing targets and filter state to settle.
    constexpr int kBlocks = 120;

    std::vector<float> in(kMixBlock * 2u);
    std::vector<float> out(kMixBlock * 2u);
    DualToneResponse resp{};

    for (int b = 0; b < kBlocks; ++b) {
        for (unsigned int f = 0; f < kMixBlock; ++f) {
            const double t = static_cast<double>(b * static_cast<int>(kMixBlock) + static_cast<int>(f)) /
                             static_cast<double>(kAndroidRate);
            const float s = static_cast<float>(
                kToneAmp * std::sin(2.0 * kPi * kLowHz * t) +
                kToneAmp * std::sin(2.0 * kPi * kHighHz * t));
            in[f * 2u] = s;
            in[f * 2u + 1u] = s;
        }
        fmod.processChannel(ch, in.data(), out.data(), kMixBlock, 2);

        if (b == kBlocks - 1) {
            double loSin = 0.0, loCos = 0.0, hiSin = 0.0, hiCos = 0.0;
            double inLoSin = 0.0, inLoCos = 0.0, inHiSin = 0.0, inHiCos = 0.0;
            for (unsigned int f = 0; f < kMixBlock; ++f) {
                const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * f / kMixBlock);
                const double t =
                    static_cast<double>(b * static_cast<int>(kMixBlock) + static_cast<int>(f)) /
                    static_cast<double>(kAndroidRate);
                const double sl = std::sin(2.0 * kPi * kLowHz * t);
                const double cl = std::cos(2.0 * kPi * kLowHz * t);
                const double sh = std::sin(2.0 * kPi * kHighHz * t);
                const double chs = std::cos(2.0 * kPi * kHighHz * t);
                const double x = in[f * 2u] * w;
                const double y = out[f * 2u] * w;
                inLoSin += x * sl; inLoCos += x * cl;
                inHiSin += x * sh; inHiCos += x * chs;
                loSin += y * sl;   loCos += y * cl;
                hiSin += y * sh;   hiCos += y * chs;
                resp.maxBitDiff = std::max(resp.maxBitDiff,
                                           std::abs(out[f * 2u] - in[f * 2u]));
                resp.maxBitDiff = std::max(resp.maxBitDiff,
                                           std::abs(out[f * 2u + 1u] - in[f * 2u + 1u]));
            }
            const double inLo = std::hypot(inLoSin, inLoCos);
            const double inHi = std::hypot(inHiSin, inHiCos);
            resp.lowGain = std::hypot(loSin, loCos) / std::max(1.0e-12, inLo);
            resp.highGain = std::hypot(hiSin, hiCos) / std::max(1.0e-12, inHi);
        }
    }
    return resp;
}

double ratioDb(double g) {
    return 20.0 * std::log10(std::max(g, 1.0e-9));
}

void testRtAudioRayRedirect(FakeFmodApi& fmod) {
    audio::FmodSourceOcclusion::stop();
    VisibleRayWorld world;
    SoundPhysicsConfig config{};
    config.environmentEvaluationRayCount = 12;
    config.environmentEvaluationRayBounces = 2;
    config.soundOcclusion = false;
    config.occlusionLowpass = false;
    config.redirectNonOccludedSounds = false;

    void* const channel = reinterpret_cast<void*>(0x2f00u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), channel),
           "attach RT Audio reflection test channel");
    audio::FmodSourceOcclusion::setListenerKinematics({1.5, 65.62, 0.5}, {}, 10.0);
    audio::FmodSourceOcclusion::setSourceKinematics(
        channel, {9.5, 65.0, 0.5}, {}, false, 10.0);

    const OcclusionModeFlags noOcclusion{false, false, false, false};
    audio::FmodSourceOcclusion::update(world, config, noOcclusion,
                                       /*rayDirectionEnabled=*/true);
    float rx = 0.0f, ry = 0.0f, rz = 0.0f;
    const bool redirected =
        audio::FmodSourceOcclusion::rtAudioRedirectPosition(channel, rx, ry, rz);
    expect(redirected && std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz),
           "RT Audio traces a real reflected source position with occlusion features off");
    expect(std::abs(rx - 9.5f) > 0.01f || std::abs(ry - 65.0f) > 0.01f ||
               std::abs(rz - 0.5f) > 0.01f,
           "ray-cast reflection changes the world-space position sent to FMOD spatialization");
    const auto active = audio::FmodSourceOcclusion::status();
    expect(active.rtTrackedSources == 1 && active.rtRedirectedSources == 1 &&
               active.rtRaycasts > 0 && active.rtReflectedEvaluations > 0 &&
               active.rtLastOffsetMeters > 0.01f,
           "RT Audio diagnostics count a live reflected source and its measured offset");
    expect(active.rtSet3DRedirects == 1,
           "RT Audio diagnostics confirm the reflected pose was requested for FMOD forwarding");

    audio::FmodSourceOcclusion::update(world, config, noOcclusion,
                                       /*rayDirectionEnabled=*/false);
    expect(!audio::FmodSourceOcclusion::rtAudioRedirectPosition(channel, rx, ry, rz),
           "turning RT Audio off clears its redirect so original FMOD positioning resumes");
    expect(audio::FmodSourceOcclusion::status().rtRedirectedSources == 0,
           "RT Audio diagnostics report zero active redirects after toggle-off");
    audio::FmodSourceOcclusion::stop();
}

void testCornerSoundRouting(FakeFmodApi& fmod) {
    audio::FmodSourceOcclusion::stop();
    fmod.resetChannels();
    const Vec3 source{1.5, 65.5, -0.5}, listener{8.5, 65.5, -0.5};
    bool sealed = false;
    VoxelWorld world([&](BlockPos p) {
        return p.x == 4 && (sealed || p.z <= -1) ? 1.0f : 0.0f;
    });
    void* const channel = reinterpret_cast<void*>(0x2f01u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), channel), "attach corner channel");
    audio::FmodSourceOcclusion::setListenerKinematics(listener, {}, 20.0);
    audio::FmodSourceOcclusion::setSourceKinematics(channel, source, {}, false, 20.0);
    SoundPhysicsConfig cfg{};
    const OcclusionModeFlags modes{true, true, true, false};
    audio::FmodSourceOcclusion::update(world, cfg, modes, false);
    float straightGain = 1.0f, cutoff = 1.0f;
    expect(audio::FmodSourceOcclusion::channelOcclusion(channel, straightGain, cutoff),
           "get baseline wall occlusion");
    audio::FmodSourceOcclusion::update(world, cfg, modes, true);
    float cornerGain = 1.0f;
    expect(audio::FmodSourceOcclusion::channelOcclusion(channel, cornerGain, cutoff) &&
               cornerGain > straightGain && cornerGain < 0.31f && cutoff < 1.0f,
           "clear corner path adds bounded muffled transmission");
    float x = 0, y = 0, z = 0;
    expect(audio::FmodSourceOcclusion::rtAudioRedirectPosition(channel, x, y, z) &&
               z > source.z && z < 1.0f,
           "corner direction transitions gradually toward the opening");
    sealed = true;
    audio::FmodSourceOcclusion::setListenerKinematics(listener, {}, 20.05);
    audio::FmodSourceOcclusion::update(world, cfg, modes, true);
    float sealedGain = 1.0f;
    audio::FmodSourceOcclusion::channelOcclusion(channel, sealedGain, cutoff);
    expect(sealedGain < cornerGain, "sealing the opening removes corner transmission");
    audio::FmodSourceOcclusion::update(world, cfg, modes, false);
    expect(!audio::FmodSourceOcclusion::rtAudioRedirectPosition(channel, x, y, z),
           "turning RT Audio off restores the original position");
    audio::FmodSourceOcclusion::stop();
}

void testAllEightOcclusionModes(FakeFmodApi& fmod) {
    fmod.resetChannels();
    fmod.setSampleRate(kAndroidRate);
    // Force fresh sample-rate pickup by stopping prior state.
    audio::FmodSourceOcclusion::stop();

    void* ch = reinterpret_cast<void*>(0x2001u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), ch),
           "attach 24 kHz channel for all-mode occlusion matrix");

    // Solid 1-block stone wall at x == 5 between listener (1.5, 65.62, 0.5) and
    // source (9.5, 65.0, 0.5); solid floor at y == 63.
    VoxelWorld oneWall([](BlockPos p) {
        if (p.y == 63) return 1.0f;
        if (p.x == 5 && p.y >= 64 && p.y <= 70 && p.z >= -6 && p.z <= 6) return 1.0f;
        return 0.0f;
    });
    const Vec3 ear{1.5, 65.62, 0.5};
    const Vec3 behindWall{9.5, 65.0, 0.5};
    const Vec3 clearFront{3.5, 65.0, 0.5};

    // 0. Clear path with ALL occlusion ON -> bit-exact unity passthrough!
    const auto clearAll = measureChannelResponse(
        fmod, ch, oneWall, true, true, true, true, ear, clearFront);
    expect(clearAll.maxBitDiff == 0.0f &&
           std::abs(clearAll.lowGain - 1.0) < 1.0e-5 &&
           std::abs(clearAll.highGain - 1.0) < 1.0e-5,
           "clear-path 3D sound stays bit-exact dry unity with all occlusion enabled");

    // 1. Default ALL ON: Occlusion=ON, SoundOcc=ON, Lowpass=ON, OccVolume=ON
    const auto allOn = measureChannelResponse(
        fmod, ch, oneWall, true, true, true, true, ear, behindWall);
    const double allOnHfDropDb = ratioDb(allOn.highGain / std::max(1.0e-9, allOn.lowGain));
    expect(allOn.lowGain > 0.045 && allOn.lowGain < 0.065,
           "ALL ON: 1-wall transmission plus Occlusion Volume is ~0.052 (-25.7 dB)");
    expect(allOnHfDropDb <= -18.0,
           "ALL ON: 2-pole wall lowpass muffles 5.2 kHz by >= 18 dB relative to 220 Hz");

    // 2. Occlusion=ON, SoundOcc=ON, Lowpass=ON, OccVolume=OFF
    const auto noVol = measureChannelResponse(
        fmod, ch, oneWall, true, true, true, false, ear, behindWall);
    const double noVolHfDropDb = ratioDb(noVol.highGain / std::max(1.0e-9, noVol.lowGain));
    expect(noVol.lowGain > 0.12 && noVol.lowGain < 0.15 && noVol.lowGain > allOn.lowGain * 2.1,
           "OccVolume=OFF removes its extra scale while retaining material transmission loss");
    expect(noVolHfDropDb <= -18.0,
           "OccVolume=OFF preserves full 2-pole lowpass wall muffling");

    // 3. Occlusion=ON, SoundOcc=ON, Lowpass=OFF, OccVolume=ON
    const auto noLp = measureChannelResponse(
        fmod, ch, oneWall, true, true, false, true, ear, behindWall);
    expect(noLp.lowGain > 0.045 && noLp.lowGain < 0.065 &&
           std::abs(noLp.highGain - noLp.lowGain) < 1.0e-4,
           "Lowpass=OFF disables filtering while retaining broadband wall transmission");

    // 4. Sound Occlusion ONLY: Occlusion=ON, SoundOcc=ON, Lowpass=OFF, OccVolume=OFF
    const auto soundOccOnly = measureChannelResponse(
        fmod, ch, oneWall, true, true, false, false, ear, behindWall);
    expect(soundOccOnly.lowGain > 0.12 && soundOccOnly.lowGain < 0.15 &&
           std::abs(soundOccOnly.highGain - soundOccOnly.lowGain) < 1.0e-4,
           "Sound Occlusion ONLY applies broadband material transmission without lowpass");

    // 5. Occlusion Lowpass ONLY: Occlusion=ON, SoundOcc=OFF, Lowpass=ON, OccVolume=OFF
    const auto lpOnly = measureChannelResponse(
        fmod, ch, oneWall, true, false, true, false, ear, behindWall);
    const double lpOnlyHfDropDb = ratioDb(lpOnly.highGain / std::max(1.0e-9, lpOnly.lowGain));
    expect(lpOnly.lowGain > 0.92 && lpOnly.lowGain <= 1.001 && lpOnlyHfDropDb <= -18.0,
           "Occlusion Lowpass ONLY preserves bass within 0.75 dB while muffling 5.2 kHz >= 18 dB");

    // 6a. Occlusion Volume ONLY (Occlusion card OFF, OccVolume card ON)
    const auto volCardOnly = measureChannelResponse(
        fmod, ch, oneWall, false, true, true, true, ear, behindWall);
    expect(volCardOnly.lowGain > 0.34 && volCardOnly.lowGain < 0.42 &&
           std::abs(volCardOnly.highGain - volCardOnly.lowGain) < 1.0e-4,
           "Standalone Occlusion Volume works when Occlusion card is OFF (flat ~0.38 gain)");

    // 6b. Occlusion Volume ONLY (Occlusion card ON, both sub-toggles OFF, OccVolume ON)
    const auto volSubOff = measureChannelResponse(
        fmod, ch, oneWall, true, false, false, true, ear, behindWall);
    expect(std::abs(volSubOff.lowGain - volCardOnly.lowGain) < 1.0e-4 &&
           std::abs(volSubOff.highGain - volSubOff.lowGain) < 1.0e-4,
           "Standalone Occlusion Volume works when SoundOcc & Lowpass sub-toggles are OFF");

    // 7. Occlusion Volume + Lowpass (SoundOcc=OFF)
    const auto volPlusLp = measureChannelResponse(
        fmod, ch, oneWall, true, false, true, true, ear, behindWall);
    const double volLpDropDb = ratioDb(volPlusLp.highGain / std::max(1.0e-9, volPlusLp.lowGain));
    expect(volPlusLp.lowGain > 0.33 && volPlusLp.lowGain < 0.42 &&
           volPlusLp.lowGain > allOn.lowGain * 1.18 && volLpDropDb <= -18.0,
           "OccVolume + Lowpass combines volume scaling and 2-pole muffling cleanly");

    // 8a. ALL OFF (Occlusion=OFF, OccVolume=OFF) -> bit-exact dry unity!
    const auto allOffCard = measureChannelResponse(
        fmod, ch, oneWall, false, true, true, false, ear, behindWall);
    expect(allOffCard.maxBitDiff == 0.0f &&
           std::abs(allOffCard.lowGain - 1.0) < 1.0e-5 &&
           std::abs(allOffCard.highGain - 1.0) < 1.0e-5,
           "Occlusion=OFF + OccVolume=OFF restores bit-exact dry unity behind wall");

    // 8b. ALL OFF via sub-toggles (Occlusion=ON, SoundOcc=OFF, Lowpass=OFF, OccVolume=OFF)
    const auto allOffSubs = measureChannelResponse(
        fmod, ch, oneWall, true, false, false, false, ear, behindWall);
    expect(allOffSubs.maxBitDiff == 0.0f,
           "SoundOcc=OFF + Lowpass=OFF + OccVolume=OFF restores bit-exact dry unity");

    std::fprintf(stderr,
                 "[occlusion-modes] allOn=(lo=%.3f,hi=%.3f,dHF=%.1fdB) "
                 "noVol=(lo=%.3f,dHF=%.1fdB) noLp=(lo=%.3f,hi=%.3f) "
                 "soundOnly=(lo=%.3f) lpOnly=(lo=%.3f,dHF=%.1fdB) "
                 "volOnly=(lo=%.3f) allOffErr=%g\n",
                 allOn.lowGain, allOn.highGain, allOnHfDropDb,
                 noVol.lowGain, noVolHfDropDb,
                 noLp.lowGain, noLp.highGain,
                 soundOccOnly.lowGain,
                 lpOnly.lowGain, lpOnlyHfDropDb,
                 volCardOnly.lowGain,
                 allOffCard.maxBitDiff);

    // Restore default FeatureState.
    auto& fs = bedrock::FeatureState::instance();
    fs.setOcclusion(true);
    fs.setSoundOcclusion(true);
    fs.setOcclusionLowpass(true);
    fs.setOcclusionVolume(true);
    audio::FmodSourceOcclusion::stop();
}

void testVoxelGeometryClickFreeAndBurstAdoption(FakeFmodApi& fmod) {
    fmod.resetChannels();
    fmod.setSampleRate(kAndroidRate);
    audio::FmodSourceOcclusion::stop();

    const SoundPhysicsConfig cfg =
        bedrock::FeatureState::instance().applyTo(SoundPhysicsConfig{});
    const OcclusionModeFlags allModes{true, true, true, true};

    // Progressive wall depth: 0 < glass(0.25) < 1 wall < 2 walls < 3 walls < 5 walls.
    auto evalThickness = [&](int thickness, float blockOcc, bool sturdy) {
        VoxelWorld w(
            [=](BlockPos p) {
                return (p.x >= 5 && p.x < 5 + thickness) ? blockOcc : 0.0f;
            },
            [=](BlockPos) { return sturdy; });
        SoundInput in;
        in.listener = {1.5, 65.62, 0.5};
        in.source = {14.5, 65.0, 0.5};
        return spr::AcousticEvaluator::evaluateDirectOcclusion(w, cfg, in, allModes);
    };

    const auto w0 = evalThickness(0, 1.0f, true);
    const auto wGlass = evalThickness(1, 1.0f, false); // non-full/glass -> 0.25 unit
    const auto w1 = evalThickness(1, 1.0f, true);
    const auto w2 = evalThickness(2, 1.0f, true);
    const auto w3 = evalThickness(3, 1.0f, true);
    const auto w5 = evalThickness(5, 1.0f, true);

    expect(w0.directGain == 1.0f && w0.directCutoff == 1.0f && w0.rayCount == 1u,
           "clear sightline terminates in 1 ray at exact unity gain/cutoff");
    expect(w0.directGain > wGlass.directGain &&
           wGlass.directGain > w1.directGain &&
           w1.directGain > w2.directGain &&
           w2.directGain > w3.directGain &&
           w3.directGain > w5.directGain &&
           w5.directGain > 0.0f && w5.directGain < 0.0001f,
           "direct gain decreases monotonically and strongly suppresses thick walls");
    std::fprintf(stderr,
                 "[wall-depth] w0=(occ=%.2f,g=%.3f,c=%.4f) glass=(%.2f,%.3f,%.4f) "
                 "w1=(%.2f,%.3f,%.4f) w2=(%.2f,%.3f,%.4f) w3=(%.2f,%.3f,%.4f) w5=(%.2f,%.3f,%.4f)\n",
                 w0.occlusion, w0.directGain, w0.directCutoff,
                 wGlass.occlusion, wGlass.directGain, wGlass.directCutoff,
                 w1.occlusion, w1.directGain, w1.directCutoff,
                 w2.occlusion, w2.directGain, w2.directCutoff,
                 w3.occlusion, w3.directGain, w3.directCutoff,
                 w5.occlusion, w5.directGain, w5.directCutoff);
    expect(w0.directCutoff > wGlass.directCutoff &&
           wGlass.directCutoff > w1.directCutoff &&
           w1.directCutoff > w2.directCutoff &&
           w2.directCutoff > w3.directCutoff &&
           w3.directCutoff > w5.directCutoff &&
           w5.directCutoff >= 0.01025f,
           "lowpass cutoff decreases monotonically from 20 kHz down to ~215 Hz");

    // 2-block mine tunnel at true Bedrock eye height (floor y=-15, air y=-14..-13,
    // solid stone ceiling y=-12..-11, upper cave y=-10..-8).
    VoxelWorld mineTunnel([](BlockPos p) {
        if (p.y <= -15) return 1.0f;
        if (p.y == -12 || p.y == -11) return 1.0f;
        if (p.y >= -7) return 1.0f;
        return 0.0f;
    });
    SoundInput inTunnel;
    inTunnel.listener = {114.56, -12.38, 48.65}; // exact real 1.26.52 player ear height
    inTunnel.source = {120.56, -13.95, 48.65};   // mob footstep 6 m ahead in same tunnel
    const auto sameTunnel =
        spr::AcousticEvaluator::evaluateDirectOcclusion(mineTunnel, cfg, inTunnel, allModes);
    expect(sameTunnel.occlusion == 0.0 && sameTunnel.directGain == 1.0f &&
           sameTunnel.directCutoff == 1.0f,
           "mob ahead in 2-block mine tunnel stays unobstructed at true -12.38 ear height");

    SoundInput upperCave = inTunnel;
    upperCave.source = {116.56, -9.80, 48.65};   // zombie in cave above 2-block stone ceiling
    const auto throughCeiling =
        spr::AcousticEvaluator::evaluateDirectOcclusion(mineTunnel, cfg, upperCave, allModes);
    expect(throughCeiling.occlusion >= 2.0 && throughCeiling.directGain < 0.25f &&
           throughCeiling.directCutoff < 0.032f,
           "zombie above 2-block stone ceiling is strongly occluded in gain and lowpass");

    // Listener standing inside an open door/stair voxel does not self-occlude.
    VoxelWorld doorFrame([](BlockPos p) {
        return (p.x == 1 && p.y == 65 && p.z == 0) ? 1.0f : 0.0f;
    });
    SoundInput doorIn;
    doorIn.listener = {1.5, 65.62, 0.5};
    doorIn.source = {6.5, 65.2, 0.5};
    const auto doorRes =
        spr::AcousticEvaluator::evaluateDirectOcclusion(doorFrame, cfg, doorIn, allModes);
    expect(doorRes.occlusion == 0.0 && doorRes.directGain == 1.0f,
           "block occupying listener eye cell does not falsely occlude clear front sound");

    // Underwater muffling works even in clear open water.
    VoxelWorld lake([](BlockPos) { return 0.0f; }, nullptr,
                    [](BlockPos p) { return p.y <= 62; });
    SoundInput underwaterIn;
    underwaterIn.listener = {0.5, 60.62, 0.5};
    underwaterIn.source = {5.5, 60.5, 0.5};
    underwaterIn.listenerUnderwater = true;
    const auto uwRes =
        spr::AcousticEvaluator::evaluateDirectOcclusion(lake, cfg, underwaterIn, allModes);
    expect(std::abs(uwRes.directCutoff - 0.10f) < 1.0e-4f,
           "submerged listener applies smooth underwater lowpass cutoff");

    // First-sample occlusion snap + click-free wall-crossing transition + 5.1 surround.
    VoxelWorld wall([](BlockPos p) { return p.x == 5 ? 1.0f : 0.0f; });
    void* chClick = reinterpret_cast<void*>(0x2100u);
    void* ch51 = reinterpret_cast<void*>(0x2101u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), chClick) &&
           audio::FmodSourceOcclusion::attach(fmod.system(), ch51),
           "attach click-test and 5.1 surround channels");
    audio::FmodSourceOcclusion::setListenerPosition({1.5, 65.62, 0.5});
    audio::FmodSourceOcclusion::setSourcePosition(chClick, {9.5, 65.0, 0.5});
    audio::FmodSourceOcclusion::setSourcePosition(ch51, {9.5, 65.0, 0.5});
    expect(audio::FmodSourceOcclusion::hasPendingInitialOcclusion(),
           "newly positioned channels flag immediate first-frame occlusion evaluation");
    audio::FmodSourceOcclusion::update(wall, cfg, allModes);
    expect(!audio::FmodSourceOcclusion::hasPendingInitialOcclusion(),
           "immediate occlusion flag clears right after evaluation");

    // Block 0 starts behind wall -> sample 0 must ALREADY be attenuated (no full-volume pop).
    std::vector<float> sineIn(kMixBlock * 2u);
    std::vector<float> sineOut(kMixBlock * 2u);
    auto fillSine = [&](int blockIdx, double freqHz) {
        for (unsigned int f = 0; f < kMixBlock; ++f) {
            const double t =
                static_cast<double>(blockIdx * static_cast<int>(kMixBlock) + static_cast<int>(f)) /
                static_cast<double>(kAndroidRate);
            const float s = static_cast<float>(0.7 * std::sin(2.0 * kPi * freqHz * t));
            sineIn[f * 2u] = s;
            sineIn[f * 2u + 1u] = s;
        }
    };
    fillSine(0, 440.0);
    fmod.processChannel(chClick, sineIn.data(), sineOut.data(), kMixBlock, 2);
    float maxFirstBlock = 0.0f;
    float maxStep = 0.0f;
    float prevSample = 0.0f;
    for (unsigned int f = 0; f < kMixBlock; ++f) {
        const float y = sineOut[f * 2u];
        maxFirstBlock = std::max(maxFirstBlock, std::abs(y));
        maxStep = std::max(maxStep, std::abs(y - prevSample));
        prevSample = y;
    }
    expect(maxFirstBlock < 0.25f,
           "occluded sound starts attenuated from sample zero (no un-occluded initial pop)");

    // Source steps out from behind wall into clear view: transition stays click-free.
    audio::FmodSourceOcclusion::setSourcePosition(chClick, {3.5, 65.0, 0.5});
    audio::FmodSourceOcclusion::update(wall, cfg, allModes);
    fillSine(1, 440.0);
    fmod.processChannel(chClick, sineIn.data(), sineOut.data(), kMixBlock, 2);
    for (unsigned int f = 0; f < kMixBlock; ++f) {
        const float y = sineOut[f * 2u];
        maxStep = std::max(maxStep, std::abs(y - prevSample));
        prevSample = y;
    }
    // Pure 0.7 * sin(2*pi*440*t) at 24 kHz has max natural step 0.7 * 2*pi*440/24000 = 0.0806.
    expect(maxStep < 0.12f,
           "stepping out from behind a wall transitions smoothly with zero click discontinuity");

    // 5.1 surround (6 channels): surround right (ch 5) gets full lowpass, LFE (ch 3) stays silent.
    std::vector<float> in51(kMixBlock * 6u, 0.0f);
    std::vector<float> out51(kMixBlock * 6u, 0.0f);
    for (int b = 0; b < 3; ++b) {
        for (unsigned int f = 0; f < kMixBlock; ++f) {
            const double t =
                static_cast<double>(b * static_cast<int>(kMixBlock) + static_cast<int>(f)) /
                static_cast<double>(kAndroidRate);
            const float hf = static_cast<float>(0.6 * std::sin(2.0 * kPi * 5500.0 * t));
            in51[f * 6u + 2u] = hf; // Center
            in51[f * 6u + 5u] = hf; // Surround Right
        }
        fmod.processChannel(ch51, in51.data(), out51.data(), kMixBlock, 6);
    }
    float peakCenter = 0.0f, peakSurroundR = 0.0f, peakSilentCh = 0.0f;
    for (unsigned int f = 0; f < kMixBlock; ++f) {
        peakCenter = std::max(peakCenter, std::abs(out51[f * 6u + 2u]));
        peakSurroundR = std::max(peakSurroundR, std::abs(out51[f * 6u + 5u]));
        peakSilentCh = std::max(peakSilentCh, std::abs(out51[f * 6u + 3u]));
    }
    expect(peakCenter < 0.025f && std::abs(peakCenter - peakSurroundR) < 1.0e-6f &&
           peakSilentCh == 0.0f,
           "5.1 surround center & rear channels receive identical 2-pole lowpass with zero bleed");

    audio::FmodSourceOcclusion::stop();

    // Multi-sound same-tick burst via FmodSourceTap lock-free pending & kinematics rings:
    // queue 24 channels in ONE tick (12 behind wall, 12 in clear view) — zero dropped!
    audio::FmodSourceTap::resetChannelRingsForTest();
    audio::FmodListenerPose listenerPose{};
    listenerPose.x = 1.0f;
    listenerPose.y = 2.0f;
    listenerPose.z = 3.0f;
    listenerPose.vx = 4.0f;
    listenerPose.vy = 5.0f;
    listenerPose.vz = 6.0f;
    listenerPose.forwardZ = 2.0f;
    listenerPose.upY = 1.0f;
    listenerPose.upZ = 1.0f; // deliberately non-orthogonal; capture must fix the basis
    listenerPose.hasOrientation = true;
    audio::FmodSourceTap::recordListenerPoseForTest(listenerPose);
    const auto capturedPose = audio::FmodSourceTap::listenerPose();
    expect(capturedPose.hasOrientation && capturedPose.x == 1.0f &&
           capturedPose.y == 2.0f && capturedPose.z == 3.0f &&
           capturedPose.vx == 4.0f && capturedPose.vy == 5.0f && capturedPose.vz == 6.0f,
           "FMOD listener pose capture retains position and velocity for HRTF routing");
    const float forwardLength = std::sqrt(capturedPose.forwardX * capturedPose.forwardX +
                                          capturedPose.forwardY * capturedPose.forwardY +
                                          capturedPose.forwardZ * capturedPose.forwardZ);
    const float upLength = std::sqrt(capturedPose.upX * capturedPose.upX +
                                     capturedPose.upY * capturedPose.upY +
                                     capturedPose.upZ * capturedPose.upZ);
    const float basisDot = capturedPose.forwardX * capturedPose.upX +
                           capturedPose.forwardY * capturedPose.upY +
                           capturedPose.forwardZ * capturedPose.upZ;
    expect(std::abs(forwardLength - 1.0f) < 1.0e-6f &&
           std::abs(upLength - 1.0f) < 1.0e-6f && std::abs(basisDot) < 1.0e-6f,
           "FMOD listener forward/up vectors are normalized and orthogonal for HRTF");
    audio::hrtf::RelativePosition hrtfPosition{};
    expect(audio::hrtf::toListenerSpace(capturedPose, 1.0f, 2.0f, 13.0f, hrtfPosition) &&
           std::abs(hrtfPosition.x) < 1.0e-6f && std::abs(hrtfPosition.y) < 1.0e-6f &&
           std::abs(hrtfPosition.z + 10.0f) < 1.0e-6f,
           "HRTF coordinates map a source in front to OpenAL negative Z");
    expect(audio::hrtf::toListenerSpace(capturedPose, 11.0f, 2.0f, 3.0f, hrtfPosition) &&
           std::abs(hrtfPosition.x - 10.0f) < 1.0e-6f &&
           std::abs(hrtfPosition.y) < 1.0e-6f && std::abs(hrtfPosition.z) < 1.0e-6f,
           "HRTF coordinates map world-right to listener-right");
    listenerPose.forwardX = 1.0f;
    listenerPose.forwardZ = 0.0f;
    listenerPose.upX = 2.0f;
    listenerPose.upY = 0.0f;
    listenerPose.upZ = 0.0f; // parallel vectors cannot define a valid head orientation
    audio::FmodSourceTap::recordListenerPoseForTest(listenerPose);
    const auto invalidPose = audio::FmodSourceTap::listenerPose();
    expect(!invalidPose.hasOrientation,
           "invalid FMOD listener basis is rejected instead of used for HRTF");
    expect(!audio::hrtf::toListenerSpace(invalidPose, 0.0f, 0.0f, 1.0f, hrtfPosition),
           "HRTF routing refuses to guess when listener orientation is invalid");

    constexpr int kBurst = 24;
    for (int i = 0; i < kBurst; ++i) {
        void* c = reinterpret_cast<void*>(0x3000u + static_cast<std::uintptr_t>(i));
        audio::FmodSourceTap::recordWorld3DChannelForTest(c);
        const float sx = (i % 2 == 0) ? 10.5f : 3.0f;
        audio::FmodSourceTap::recordChannel3DForTest(
            c, sx, 65.0f, static_cast<float>(i) * 0.1f, 0.0f, 0.0f, 0.0f, false, 10.0);
    }
    static void* s_sys = nullptr;
    s_sys = fmod.system();
    int drained = 0;
    audio::FmodSourceTap::drainPendingChannels([](void* c) noexcept {
        audio::FmodSourceOcclusion::adoptChannel(s_sys, c);
    });
    audio::FmodSourceTap::drainChannelKinematics(
        [](void* c, const audio::FmodChannelKinematics& k) noexcept {
            audio::FmodSourceOcclusion::setSourceKinematics(
                c, {k.x, k.y, k.z}, {k.vx, k.vy, k.vz}, k.hasVelocity, k.timeSeconds);
        });
    drained = static_cast<int>(audio::FmodSourceOcclusion::status().attachedSources);
    expect(drained == kBurst, "24-channel same-tick 3D burst adopts all 24 channels with zero drops");
    expect(audio::FmodSourceTap::consumePendingChannel() == nullptr,
           "pending channel ring is completely drained and never replays stale handles");

    audio::FmodSourceOcclusion::setListenerPosition({1.5, 65.62, 0.5});

    // The unified source-ray ceiling (200) settles a 24-source burst across
    // a few update cycles rather than one oversized pass: deferred sources
    // gain priority on the next cycle (bounded fairness). All cycles run
    // BEFORE the first mix block because the occlusion DSP snaps on its very
    // first rendered block; rendering in between would pin still-deferred
    // channels to their pre-evaluation state (later changes only slew with
    // the 75 ms close tau).
    for (int cycle = 0; cycle < 4; ++cycle) {
        audio::FmodSourceOcclusion::update(wall, cfg, allModes);
    }

    std::array<float, 256> dcIn{};
    std::array<float, 256> dcOut{};
    dcIn.fill(0.5f);
    bool allBurstCorrect = true;
    for (int i = 0; i < kBurst; ++i) {
        void* c = reinterpret_cast<void*>(0x3000u + static_cast<std::uintptr_t>(i));
        fmod.processChannel(c, dcIn.data(), dcOut.data(), 128, 2);
        fmod.processChannel(c, dcIn.data(), dcOut.data(), 128, 2);
        const float y = dcOut.back();
        if (i % 2 == 0) {
            if (!(y > 0.02f && y < 0.04f)) allBurstCorrect = false;
        } else {
            if (std::abs(y - 0.5f) > 1.0e-6f) allBurstCorrect = false;
        }
    }
    if (!allBurstCorrect) {
        for (int i = 0; i < kBurst; ++i) {
            void* c = reinterpret_cast<void*>(0x3000u + static_cast<std::uintptr_t>(i));
            fmod.processChannel(c, dcIn.data(), dcOut.data(), 128, 2);
            std::printf("[burst] ch%02d y=%.6f expect=%s\n", i,
                        static_cast<double>(dcOut.back()),
                        (i % 2 == 0) ? "0.02-0.04" : "0.5");
        }
    }
    expect(allBurstCorrect,
           "all 24 simultaneous burst channels carry independent occluded vs clear states within a few budgeted update cycles");
    audio::FmodSourceOcclusion::stop();
}

// Estimates dominant frequency of a resampled mono tone using windowed DFT peak +
// parabolic bin interpolation.
double measureResampledToneHz(double baseFreqHz, float pitchRatio) {
    constexpr int N = 4096;
    std::array<double, N> sig{};
    for (int n = 0; n < N; ++n) {
        const double srcTime = (static_cast<double>(n) * static_cast<double>(pitchRatio)) /
                               static_cast<double>(kAndroidRate);
        const double win = 0.5 - 0.5 * std::cos(2.0 * kPi * n / N);
        sig[n] = win * std::sin(2.0 * kPi * baseFreqHz * srcTime);
    }
    int bestBin = 1;
    double bestMag = 0.0;
    std::array<double, 256> mags{};
    for (int k = 20; k < 200; ++k) {
        double re = 0.0, im = 0.0;
        const double w = 2.0 * kPi * k / N;
        for (int n = 0; n < N; ++n) {
            re += sig[n] * std::cos(w * n);
            im -= sig[n] * std::sin(w * n);
        }
        mags[k] = std::hypot(re, im);
        if (mags[k] > bestMag) { bestMag = mags[k]; bestBin = k; }
    }
    const double a = mags[bestBin - 1];
    const double b = mags[bestBin];
    const double c = mags[bestBin + 1];
    const double denom = a - 2.0 * b + c;
    const double delta = (std::abs(denom) > 1.0e-12) ? (0.5 * (a - c) / denom) : 0.0;
    return (static_cast<double>(bestBin) + delta) * static_cast<double>(kAndroidRate) / N;
}

void testDopplerEffectComprehensive(FakeFmodApi& fmod) {
    fmod.resetChannels();
    fmod.setSampleRate(kAndroidRate);
    audio::FmodSourceOcclusion::stop();

    // 1. Direct physical formula invariants.
    const Vec3 listener{0.0, 65.62, 0.0};
    expect(audio::doppler::computePitchRatio(listener, {}, {12.0, 65.62, 0.0}, {}) == 1.0f,
           "stationary listener & source produce exact 1.000 Doppler ratio");
    expect(audio::doppler::computePitchRatio(
               listener, {0.0, 0.0, 25.0}, {15.0, 65.62, 0.0}, {}) == 1.0f,
           "purely perpendicular motion produces exact 1.000 Doppler ratio");

    // Self-footstep & hand-action capsule guard even while sprint-jumping / falling!
    expect(audio::doppler::computePitchRatio(
               listener, {6.5, -14.0, 0.0}, {0.2, 64.00, -0.1}, {}) == 1.0f,
           "player own footsteps stay at exact 1.000 pitch while sprint-jumping/falling");
    expect(audio::doppler::computePitchRatio(
               listener, {30.0, -10.0, 0.0}, {0.4, 65.40, 0.3}, {}) == 1.0f,
           "player own eating/bow/hand sounds stay at exact 1.000 pitch during elytra flight");

    // Sprinting (5.6 m/s), minecart (8 m/s), falling (20 m/s), elytra (33 m/s) past static source.
    const float sprintIn =
        audio::doppler::computePitchRatio(listener, {5.6, 0.0, 0.0}, {10.0, 65.62, 0.0}, {});
    const float sprintOut =
        audio::doppler::computePitchRatio(listener, {-5.6, 0.0, 0.0}, {10.0, 65.62, 0.0}, {});
    const float cartIn =
        audio::doppler::computePitchRatio(listener, {8.0, 0.0, 0.0}, {10.0, 65.62, 0.0}, {});
    const float elytraIn =
        audio::doppler::computePitchRatio(listener, {33.0, 0.0, 0.0}, {15.0, 65.62, 0.0}, {});
    const float elytraOut =
        audio::doppler::computePitchRatio(listener, {-33.0, 0.0, 0.0}, {15.0, 65.62, 0.0}, {});
    expect(sprintIn > 1.025f && sprintOut < 0.975f,
           "sprinting toward/away from campfire produces clearly audible symmetric Doppler");
    expect(elytraIn > cartIn && cartIn > sprintIn && sprintIn > 1.0f &&
           elytraOut < sprintOut && sprintOut < 1.0f,
           "Doppler shift scales monotonically from sprinting -> minecart -> elytra");

    // Extreme velocity clamping & NaN immunity.
    const float supersonic =
        audio::doppler::computePitchRatio(listener, {9999.0, 0.0, 0.0},
                                          {20.0, 65.62, 0.0}, {-9999.0, 0.0, 0.0});
    expect(std::isfinite(supersonic) && supersonic <= audio::doppler::kMaxPitchRatio &&
           supersonic >= audio::doppler::kMinPitchRatio,
           "extreme speeds stay finite and clamped within [0.65, 1.50]");
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    expect(audio::doppler::computePitchRatio({nanVal, 0.0, 0.0}, {}, {5.0, 0.0, 0.0}, {}) == 1.0f,
           "NaN coordinates fail safe to exact 1.000 pitch");

    // 2. Full moving-source arrow flyby through FmodSourceOcclusion -> FMOD setPitch + PCM!
    void* chArrow = reinterpret_cast<void*>(0x4001u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), chArrow),
           "attach arrow channel for live FMOD Doppler flyby");
    expect(audio::FmodSourceOcclusion::status().pitchControlAvailable,
           "FMOD ChannelControl::setPitch resolved cleanly");

    double t = 100.0;
    audio::FmodSourceOcclusion::setListenerKinematics(listener, {}, t);
    float peakApproachPitch = 1.0f;
    float minRecedePitch = 1.0f;
    float midFlybyPitch = 0.0f;
    float maxFrameJump = 0.0f;
    float prevPitch = 1.0f;

    // Arrow flies from x = -28 m to x = +28 m at +40 m/s, passing 1.6 m off to the side.
    for (int frame = 0; frame <= 84; ++frame) {
        t = 100.0 + frame * (1.0 / 60.0);
        const double ax = -28.0 + 40.0 * (frame / 60.0);
        audio::FmodSourceOcclusion::setSourceKinematics(
            chArrow, {ax, 65.62, 1.6}, {40.0, 0.0, 0.0}, /*hasExplicitVelocity=*/true, t);
        audio::FmodSourceOcclusion::updateDoppler(t, /*dopplerEnabled=*/true);
        const float p = fmod.getChannelPitch(chArrow);
        expect(std::isfinite(p) && p >= 0.65f && p <= 1.50f, "flyby frame pitch valid");
        if (ax < -5.0) peakApproachPitch = std::max(peakApproachPitch, p);
        if (std::abs(ax) < 0.35) midFlybyPitch = p;
        if (ax > 8.0) minRecedePitch = std::min(minRecedePitch, p);
        if (frame > 1) maxFrameJump = std::max(maxFrameJump, std::abs(p - prevPitch));
        prevPitch = p;
    }

    const double approachHz = measureResampledToneHz(440.0, peakApproachPitch);
    const double recedeHz = measureResampledToneHz(440.0, minRecedePitch);
    expect(peakApproachPitch > 1.20f && approachHz > 525.0,
           "approaching 40 m/s arrow shifts 440 Hz tone above 525 Hz");
    expect(minRecedePitch < 0.85f && recedeHz < 375.0,
           "receding 40 m/s arrow drops 440 Hz tone below 375 Hz");
    expect(midFlybyPitch > 0.90f && midFlybyPitch < 1.18f && maxFrameJump < 0.12f,
           "closest-approach pass-by glides smoothly through unity with zero spike");

    // 3. Finite-difference source velocity (Bedrock passes zero vel) + idle decay!
    void* chMob = reinterpret_cast<void*>(0x4002u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), chMob),
           "attach zero-explicit-vel moving source channel");
    for (int step = 0; step < 12; ++step) {
        t += 0.050; // 20 Hz game tick
        const double mx = 30.0 - 18.0 * (step * 0.050); // approaching at 18 m/s
        audio::FmodSourceOcclusion::setSourceKinematics(
            chMob, {mx, 65.62, 0.0}, {0.0, 0.0, 0.0}, /*hasExplicitVelocity=*/false, t);
        audio::FmodSourceOcclusion::updateDoppler(t, /*dopplerEnabled=*/true);
    }
    const float fdApproach = fmod.getChannelPitch(chMob);
    expect(fdApproach > 1.07f,
           "finite-difference tracker produces clean approaching Doppler when FMOD vel is zero");

    // Source stops moving -> smoothly returns to exact 1.000!
    for (int step = 0; step < 20; ++step) {
        t += 0.050;
        audio::FmodSourceOcclusion::updateDoppler(t, /*dopplerEnabled=*/true);
    }
    expect(std::abs(fmod.getChannelPitch(chMob) - 1.0f) < 1.0e-4f,
           "stopped source smoothly decays back to exact 1.000 pitch");

    // 4. Stepped 20 Hz player movement sampled at 60 Hz + /tp teleport immunity!
    audio::doppler::VelocityTracker playerVel;
    void* chCampfire = reinterpret_cast<void*>(0x4003u);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), chCampfire),
           "attach stationary campfire channel");
    audio::FmodSourceOcclusion::setSourcePosition(chCampfire, {40.0, 65.62, 0.0});

    double playerX = 0.0;
    float minSteady = 10.0f, maxSteady = 0.0f;
    for (int frame = 0; frame < 60; ++frame) {
        t += 1.0 / 60.0;
        if (frame % 3 == 0) playerX += 14.0 * 0.050; // stepped 20 Hz horse/elytra at 14 m/s
        const Vec3 pv = playerVel.observe({playerX, 65.62, 0.0}, t);
        audio::FmodSourceOcclusion::setListenerKinematics({playerX, 65.62, 0.0}, pv, t);
        audio::FmodSourceOcclusion::updateDoppler(t, /*dopplerEnabled=*/true);
        if (frame >= 24) {
            const float p = fmod.getChannelPitch(chCampfire);
            minSteady = std::min(minSteady, p);
            maxSteady = std::max(maxSteady, p);
        }
    }
    expect(minSteady > 1.055f && (maxSteady - minSteady) < 0.018f,
           "20 Hz stepped player motion at 60 Hz produces rock-steady Doppler with minimal ripple");

    // Instant 500-block /tp command -> velocity resets immediately to zero!
    t += 1.0 / 60.0;
    const Vec3 postTpVel = playerVel.observe({500.0, 80.0, -300.0}, t);
    expect(postTpVel.lengthSquared() == 0.0,
           "/tp teleport immediately resets listener velocity to exact zero (no pitch spike)");

    // 5. Paused holdoff + custom random basePitch (0.82) + dynamic game pitch (1.15)
    //    + exact toggle-OFF restoration!
    void* chCart = reinterpret_cast<void*>(0x4004u);
    fmod.setChannelPaused(chCart, true);
    fmod.setChannelPitch(chCart, 1.0f);
    expect(audio::FmodSourceOcclusion::attach(fmod.system(), chCart),
           "attach paused minecart channel");
    t += 0.020;
    audio::FmodSourceOcclusion::setListenerKinematics({0.0, 65.62, 0.0}, {}, t);
    audio::FmodSourceOcclusion::setSourceKinematics(
        chCart, {12.0, 65.62, 0.0}, {-20.0, 0.0, 0.0}, true, t);
    audio::FmodSourceOcclusion::updateDoppler(t, true);
    expect(fmod.getSetPitchCalls(chCart) == 0u,
           "Doppler waits while newly created channel is still paused");

    // Minecraft sets random pitch 0.82 and unpauses!
    fmod.setChannelPitch(chCart, 0.82f);
    fmod.setChannelPaused(chCart, false);
    for (int i = 0; i < 12; ++i) {
        t += 0.020;
        audio::FmodSourceOcclusion::updateDoppler(t, true);
    }
    const float cartShifted = fmod.getChannelPitch(chCart);
    expect(cartShifted > 0.82f * 1.09f && cartShifted < 0.82f * 1.15f,
           "Doppler multiplies Minecraft custom 0.82 basePitch accurately");

    // Game dynamically raises minecart base pitch to 1.15 mid-ride!
    fmod.setChannelPitch(chCart, 1.15f);
    t += 0.020;
    audio::FmodSourceOcclusion::updateDoppler(t, true);
    const float cartDynamic = fmod.getChannelPitch(chCart);
    expect(cartDynamic > 1.15f * 1.09f && cartDynamic < 1.15f * 1.15f,
           "Doppler detects and preserves dynamic game pitch updates (1.15 * ratio)");

    // Toggle Doppler Effect OFF in Mod Menu -> immediately restores exact 1.15 basePitch!
    audio::FmodSourceOcclusion::updateDoppler(t + 0.016, /*dopplerEnabled=*/false);
    expect(std::abs(fmod.getChannelPitch(chCart) - 1.15f) < 1.0e-5f,
           "toggling Doppler Effect OFF immediately restores exact 1.15 game basePitch");

    // 6. Combined Occlusion + Doppler behind a stone wall AND Doppler-only mode!
    VoxelWorld wall([](BlockPos p) { return p.x == 5 ? 1.0f : 0.0f; });
    const SoundPhysicsConfig cfg =
        bedrock::FeatureState::instance().applyTo(SoundPhysicsConfig{});
    audio::FmodSourceOcclusion::setListenerKinematics({1.5, 65.62, 0.5}, {}, t + 0.05);
    audio::FmodSourceOcclusion::setSourceKinematics(
        chCart, {12.0, 65.62, 0.5}, {-22.0, 0.0, 0.0}, true, t + 0.05);
    audio::FmodSourceOcclusion::update(wall, cfg, {true, true, true, true});
    for (int i = 1; i <= 4; ++i) {
        audio::FmodSourceOcclusion::updateDoppler(t + 0.05 + i * 0.025, true);
    }

    std::array<float, kMixBlock * 2u> inBuf{};
    std::array<float, kMixBlock * 2u> outBuf{};
    for (int blk = 0; blk < 2; ++blk) {
        for (unsigned int f = 0; f < kMixBlock; ++f) {
            const unsigned int idx = static_cast<unsigned int>(blk) * kMixBlock + f;
            const float s = static_cast<float>(
                0.5 * std::sin(2.0 * kPi * 4800.0 * static_cast<double>(idx) / kAndroidRate));
            inBuf[f * 2u] = s;
            inBuf[f * 2u + 1u] = s;
        }
        fmod.processChannel(chCart, inBuf.data(), outBuf.data(), kMixBlock, 2);
    }
    float wallPeak = 0.0f;
    for (float s : outBuf) wallPeak = std::max(wallPeak, std::abs(s));
    expect(fmod.getChannelPitch(chCart) > 1.15f * 1.08f && wallPeak < 0.028f,
           "moving source behind wall receives BOTH Doppler pitch shift AND occlusion muffling");

    // Turn ALL occlusion off while leaving Doppler ON -> bit-exact unity audio + active Doppler!
    audio::FmodSourceOcclusion::clearOcclusionTargets();
    // Stronger wall transmission needs the configured opening tau to settle before
    // demanding bit-exact dry passthrough.
    for (int i = 0; i < 24; ++i) {
        fmod.processChannel(chCart, inBuf.data(), outBuf.data(), kMixBlock, 2);
    }
    float dryDiff = 0.0f;
    for (std::size_t i = 0; i < inBuf.size(); ++i) {
        dryDiff = std::max(dryDiff, std::abs(outBuf[i] - inBuf[i]));
    }
    expect(dryDiff == 0.0f && fmod.getChannelPitch(chCart) > 1.15f * 1.08f,
           "Doppler-only mode leaves direct audio bit-exact dry while shifting pitch");

    const auto st = audio::FmodSourceOcclusion::status();
    std::fprintf(stderr,
                 "[doppler] sprint=(+%.3f,-%.3f) elytra=(+%.3f,-%.3f) "
                 "arrow=(%.3f/%.1fHz -> %.3f -> %.3f/%.1fHz) fd=%.3f "
                 "stepped=[%.3f..%.3f] cart=%.3f updates=%llu\n",
                 sprintIn, sprintOut, elytraIn, elytraOut,
                 peakApproachPitch, approachHz, midFlybyPitch, minRecedePitch, recedeHz,
                 fdApproach, minSteady, maxSteady, cartDynamic,
                 static_cast<unsigned long long>(st.dopplerUpdates));

    audio::FmodSourceOcclusion::stop();
    expect(std::abs(fmod.getChannelPitch(chCart) - 1.15f) < 1.0e-5f,
           "FmodSourceOcclusion::stop() restores exact basePitch on detach");

    // 7. Armed/disarmed playSound fast-path (menu exclusion) + 48-slot pool reaping +
    //    doorway diffraction + FMOD get3DAttributes fallback.
    expect(!audio::FmodSourceOcclusion::isArmed(),
           "stop() disarms playSound auto-attach so main-menu audio is never touched");
    expect(!audio::FmodSourceOcclusion::attachIfArmed(
               fmod.system(), reinterpret_cast<void*>(0x5000u)),
           "attachIfArmed is a strict no-op when disarmed (main menu / all features off)");
    audio::FmodSourceOcclusion::setArmed(true);
    for (std::uintptr_t i = 0; i < 48; ++i) {
        expect(audio::FmodSourceOcclusion::attachIfArmed(
                   fmod.system(), reinterpret_cast<void*>(0x5000u + i)),
               "attachIfArmed populates full 48-channel active pool");
    }
    fmod.setFinishedBelow(0x501eu); // reap first 30 channels
    for (std::uintptr_t i = 0; i < 30; ++i) {
        expect(audio::FmodSourceOcclusion::attachIfArmed(
                   fmod.system(), reinterpret_cast<void*>(0x5030u + i)),
               "attachIfArmed reaps finished channels and attaches 30 replacements");
    }
    expect(audio::FmodSourceOcclusion::status().attachedSources == 48u,
           "full 48-slot pool maintained cleanly across churn with zero leaks");

    // Verify FMOD get3DAttributes fallback refreshes channel coordinates & velocity
    // even if setSourceKinematics was never explicitly called on that handle.
    void* chFmod3D = reinterpret_cast<void*>(0x504du);
    fmod.setChannel3D(chFmod3D, 14.0f, 65.62f, 0.5f, -25.0f, 0.0f, 0.0f);
    audio::FmodSourceOcclusion::setListenerKinematics({1.5, 65.62, 0.5}, {}, 200.0);
    audio::FmodSourceOcclusion::update(wall, cfg, {true, true, true, true});
    audio::FmodSourceOcclusion::updateDoppler(200.0, true);
    expect(fmod.getChannelPitch(chFmod3D) > 1.12f,
           "FMOD get3DAttributes auto-refresh supplies position & velocity for Doppler");

    // Open doorway diffraction: wall at x == 5 with doorway opening at z in [1, 2).
    VoxelWorld doorway([](BlockPos p) {
        if (p.x != 5) return 0.0f;
        if (p.z == 1 && (p.y == 64 || p.y == 65)) return 0.0f; // open 1x2 doorway
        return 1.0f;
    });
    SoundInput deepBehind{{9.5, 65.0, -3.5}, {1.5, 65.62, 1.5}};
    SoundInput throughDoor{{9.5, 65.0, 1.5}, {1.5, 65.62, 1.5}};
    const auto resBehind =
        spr::AcousticEvaluator::evaluateDirectOcclusion(doorway, cfg, deepBehind, {true, true, true, true});
    const auto resDoor =
        spr::AcousticEvaluator::evaluateDirectOcclusion(doorway, cfg, throughDoor, {true, true, true, true});
    expect(resBehind.occlusion >= 1.0 && resBehind.directGain < 0.35f &&
           resDoor.occlusion == 0.0 && resDoor.directGain == 1.0f && resDoor.directCutoff == 1.0f,
           "open doorway passes clear sound while adjacent solid wall strongly occludes");

    fmod.setFinishedBelow(0);
    audio::FmodSourceOcclusion::stop();

    // 8. DSP dual-grain Doppler fallback verification (when FMOD setPitch is absent):
    //    processes live 24 kHz 440 Hz stereo PCM through readCallback and confirms true
    //    upward frequency shift on approach, downward frequency shift on recede, zero
    //    clipping, and bit-exact unity when stationary or toggled off.
    auto measureDspFallbackHz = [&](Vec3 srcVel, bool enabled, float& maxPeak,
                                    float& maxDryErr) -> double {
        audio::FmodSourceOcclusion::setForceDspDopplerForTest(true);
        void* ch = reinterpret_cast<void*>(0x6001u);
        audio::FmodSourceOcclusion::attach(fmod.system(), ch);
        audio::FmodSourceOcclusion::setListenerKinematics({0.0, 65.62, 0.0}, {}, 300.0);
        audio::FmodSourceOcclusion::setSourceKinematics(
            ch, {18.0, 65.62, 0.0}, srcVel, true, 300.0);
        audio::FmodSourceOcclusion::updateDoppler(300.0, enabled);

        constexpr int kWarmBlocks = 6;
        constexpr int kMeasFrames = 4096;
        constexpr int kMeasBlocks = kMeasFrames / static_cast<int>(kMixBlock);
        std::array<float, kMixBlock * 2u> ib{};
        std::array<float, kMixBlock * 2u> ob{};
        std::array<double, kMeasFrames> captured{};
        maxPeak = 0.0f;
        maxDryErr = 0.0f;
        for (int b = 0; b < kWarmBlocks + kMeasBlocks; ++b) {
            for (unsigned int f = 0; f < kMixBlock; ++f) {
                const int sampleIdx = b * static_cast<int>(kMixBlock) + static_cast<int>(f);
                const float s = static_cast<float>(
                    0.5 * std::sin(2.0 * kPi * 440.0 * sampleIdx / kAndroidRate));
                ib[f * 2u] = s;
                ib[f * 2u + 1u] = s;
            }
            fmod.processChannel(ch, ib.data(), ob.data(), kMixBlock, 2);
            for (unsigned int f = 0; f < kMixBlock; ++f) {
                const float y = ob[f * 2u];
                if (!std::isfinite(y)) maxPeak = 999.0f;
                maxPeak = std::max(maxPeak, std::abs(y));
                if (b >= kWarmBlocks) {
                    maxDryErr = std::max(maxDryErr, std::abs(y - ib[f * 2u]));
                    const int idx =
                        (b - kWarmBlocks) * static_cast<int>(kMixBlock) + static_cast<int>(f);
                    const double win = 0.5 - 0.5 * std::cos(2.0 * kPi * idx / kMeasFrames);
                    captured[static_cast<std::size_t>(idx)] = win * static_cast<double>(y);
                }
            }
        }
        audio::FmodSourceOcclusion::stop();
        audio::FmodSourceOcclusion::setForceDspDopplerForTest(false);

        int bestBin = 20;
        double bestMag = 0.0;
        std::array<double, 220> mags{};
        for (int k = 20; k < 210; ++k) {
            double re = 0.0, im = 0.0;
            const double w = 2.0 * kPi * k / kMeasFrames;
            for (int n = 0; n < kMeasFrames; ++n) {
                re += captured[static_cast<std::size_t>(n)] * std::cos(w * n);
                im -= captured[static_cast<std::size_t>(n)] * std::sin(w * n);
            }
            mags[static_cast<std::size_t>(k)] = std::hypot(re, im);
            if (mags[static_cast<std::size_t>(k)] > bestMag) {
                bestMag = mags[static_cast<std::size_t>(k)];
                bestBin = k;
            }
        }
        const double a = mags[static_cast<std::size_t>(bestBin - 1)];
        const double b = mags[static_cast<std::size_t>(bestBin)];
        const double c = mags[static_cast<std::size_t>(bestBin + 1)];
        const double den = a - 2.0 * b + c;
        const double delta = (std::abs(den) > 1.0e-12) ? (0.5 * (a - c) / den) : 0.0;
        return (static_cast<double>(bestBin) + delta) * kAndroidRate / kMeasFrames;
    };

    float peakIn = 0.0f, errIn = 0.0f;
    float peakOut = 0.0f, errOut = 0.0f;
    float peakOff = 0.0f, errOff = 0.0f;
    const double dspInHz = measureDspFallbackHz({-38.0, 0.0, 0.0}, true, peakIn, errIn);
    const double dspOutHz = measureDspFallbackHz({+38.0, 0.0, 0.0}, true, peakOut, errOut);
    const double dspOffHz = measureDspFallbackHz({-38.0, 0.0, 0.0}, false, peakOff, errOff);
    std::fprintf(stderr,
                 "[doppler-dsp-fallback] approach=%.1fHz (peak=%.3f) recede=%.1fHz (peak=%.3f) "
                 "off=%.1fHz (dryErr=%g)\n",
                 dspInHz, peakIn, dspOutHz, peakOut, dspOffHz, errOff);
    expect(dspInHz > 520.0 && peakIn <= 0.55f,
           "DSP dual-grain fallback shifts approaching 440 Hz PCM above 520 Hz cleanly");
    expect(dspOutHz < 375.0 && peakOut <= 0.55f,
           "DSP dual-grain fallback shifts receding 440 Hz PCM below 375 Hz cleanly");
    expect(errOff == 0.0f && std::abs(dspOffHz - 440.0) < 0.2,
           "DSP dual-grain fallback is bit-exact dry passthrough when Doppler is off");
}

} // namespace

int main() {
    FakeFmodApi fmod;
    expect(fmod.open(), "open fake libfmod.so runtime");
    if (!fmod.lib) return 1;

    testRtAudioRayRedirect(fmod);
    testCornerSoundRouting(fmod);
    testAllEightOcclusionModes(fmod);
    testVoxelGeometryClickFreeAndBurstAdoption(fmod);
    testDopplerEffectComprehensive(fmod);

    std::printf("[occlusion+doppler] %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
