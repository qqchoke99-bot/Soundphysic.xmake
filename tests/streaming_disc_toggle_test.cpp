// Regression & end-to-end verification for 0.2.0.0:
//  1. Repeated Occlusion OFF/ON toggling (2..10x in a row, both all-off and mixed
//     modes) on a continuously streaming 3D Jukebox music disc without replaying it.
//  2. Mid-song live 3D channel re-adoption via FmodChannelTap::forEachActiveChannel +
//     FMOD ChannelControl::get3DAttributes across 5 full teardown/re-adopt cycles.
//  3. Full FMOD channel->master->OpenAL EFX chain with a single initial playSound:
//     toggling Occlusion OFF/ON 6x with 2D UI clicks (including multi-second rapid
//     toggle bursts that fade menuTailGain to 0.0) restores full Reverb + Echo +
//     Occlusion on the still-playing music disc without replaying, and sustains the
//     full cave reverb tail across quiet musical rests between notes.
//  4. Strict ZERO-EFX menu guarantee preserved across Main Menu, Pause/Settings Menu
//     in an active 30 s mega-cave, Singleplayer Paused Menu during a music disc
//     (clicks, sliders, and 2D menu music stay bit-exact dry with 0.0 tail), seamless
//     Resume back to the unpaused disc, and clean world-exit teardown.

#include "audio/FmodChannelTap.hpp"
#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "spr/WetOcclusion.hpp"
#include "audio/FmodSourceTap.hpp"
#include "bedrock/FeatureState.hpp"
#include "spr/RoomAcousticController.hpp"
#include "spzr/Version.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <unordered_map>

namespace {

using namespace sprbedrock;

int g_failures = 0;

void expect(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

struct VoxelWorld final : spr::IBlockWorld {
    struct Key {
        int x, y, z;
        bool operator==(const Key& o) const noexcept {
            return x == o.x && y == o.y && z == o.z;
        }
    };
    struct Hash {
        std::size_t operator()(const Key& k) const noexcept {
            std::size_t h = static_cast<std::size_t>(k.x) * 73856093u;
            h ^= static_cast<std::size_t>(k.y) * 19349663u;
            h ^= static_cast<std::size_t>(k.z) * 83492791u;
            return h;
        }
    };
    std::unordered_map<Key, float, Hash> blocks;

    void set(int x, int y, int z, float refl = 0.92f) { blocks[{x, y, z}] = refl; }

    void addShell(int x0, int y0, int z0, int x1, int y1, int z1, float refl = 0.92f) {
        for (int x = x0; x <= x1; ++x)
            for (int y = y0; y <= y1; ++y)
                for (int z = z0; z <= z1; ++z)
                    if (x == x0 || x == x1 || y == y0 || y == y1 || z == z0 || z == z1)
                        set(x, y, z, refl);
    }

    bool solid(spr::BlockPos p) const noexcept {
        return blocks.find({p.x, p.y, p.z}) != blocks.end();
    }
    bool water(spr::BlockPos) const noexcept override { return false; }
    float occlusion(spr::BlockPos p) const noexcept override {
        return solid(p) ? 1.0f : 0.0f;
    }
    bool sturdyFace(spr::BlockPos p, spr::Vec3) const noexcept override {
        return solid(p);
    }
    float reflectivity(spr::BlockPos p) const noexcept override {
        const auto it = blocks.find({p.x, p.y, p.z});
        return it == blocks.end() ? 0.0f : it->second;
    }
    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos* ignore) const noexcept override {
        spr::RayHit out;
        const spr::Vec3 d = to - from;
        const double len = d.length();
        if (len <= 1.0e-9) return out;
        const spr::Vec3 dir = d * (1.0 / len);
        int x = static_cast<int>(std::floor(from.x));
        int y = static_cast<int>(std::floor(from.y));
        int z = static_cast<int>(std::floor(from.z));
        const int sx = dir.x > 0 ? 1 : (dir.x < 0 ? -1 : 0);
        const int sy = dir.y > 0 ? 1 : (dir.y < 0 ? -1 : 0);
        const int sz = dir.z > 0 ? 1 : (dir.z < 0 ? -1 : 0);
        constexpr double kInf = 1.0e30;
        const double tdx = sx != 0 ? std::abs(1.0 / dir.x) : kInf;
        const double tdy = sy != 0 ? std::abs(1.0 / dir.y) : kInf;
        const double tdz = sz != 0 ? std::abs(1.0 / dir.z) : kInf;
        auto firstCross = [](double pos, double dc, int s) {
            if (s > 0) return (std::floor(pos) + 1.0 - pos) / dc;
            if (s < 0) return (pos - std::floor(pos)) / (-dc);
            return kInf;
        };
        double tmx = firstCross(from.x, dir.x, sx);
        double tmy = firstCross(from.y, dir.y, sy);
        double tmz = firstCross(from.z, dir.z, sz);
        double t = 0.0;
        spr::Vec3 normal{0.0, 0.0, 0.0};
        for (int step = 0; step < 512 && t <= len; ++step) {
            const spr::BlockPos cur{x, y, z};
            const bool ignored =
                ignore && cur.x == ignore->x && cur.y == ignore->y && cur.z == ignore->z;
            if (!ignored && solid(cur)) {
                out.hit = true;
                out.block = cur;
                out.normal = normal;
                out.point = from + dir * t;
                return out;
            }
            if (tmx <= tmy && tmx <= tmz) {
                x += sx; t = tmx; tmx += tdx; normal = {static_cast<double>(-sx), 0.0, 0.0};
            } else if (tmy <= tmz) {
                y += sy; t = tmy; tmy += tdy; normal = {0.0, static_cast<double>(-sy), 0.0};
            } else {
                z += sz; t = tmz; tmz += tdz; normal = {0.0, 0.0, static_cast<double>(-sz)};
            }
        }
        return out;
    }
};

struct FmodFns {
    void* (*system)() = nullptr;
    void (*setRate)(int) = nullptr;
    std::int32_t (*procChain)(void*, const float*, float*, unsigned int, int) = nullptr;
    std::int32_t (*procMaster)(const float*, float*, unsigned int, int) = nullptr;
    void (*setCh3D)(void*, float, float, float, float, float, float) = nullptr;
    void (*setChPaused)(void*, bool) = nullptr;
    void (*resetCh)() = nullptr;
};

constexpr float kTwoPi = 6.28318530718f;

void fillDiscChord(float* dst, unsigned int frames, int sr, unsigned int frameOffset,
                   float lowAmp = 0.16f, float highAmp = 0.14f) {
    for (unsigned int f = 0; f < frames; ++f) {
        const float t = static_cast<float>(frameOffset + f) / static_cast<float>(sr);
        // Musical chord with rich 5.2 kHz shimmer so both lowpass muffling and cave
        // reverb/echo are cleanly measurable on every single block.
        const float low = lowAmp * std::sin(kTwoPi * 330.0f * t);
        const float mid = 0.08f * std::sin(kTwoPi * 659.25f * t);
        const float high = highAmp * std::sin(kTwoPi * 5200.0f * t);
        dst[f * 2u] = low + mid + high;
        dst[f * 2u + 1u] = low + mid - high;
    }
}

double goertzelDb(const float* stereo, unsigned int frames, int sr, float freqHz) {
    const double w = 2.0 * 3.14159265358979323846 * static_cast<double>(freqHz) /
                     static_cast<double>(sr);
    const double coeff = 2.0 * std::cos(w);
    double s1 = 0.0;
    double s2 = 0.0;
    for (unsigned int f = 0; f < frames; ++f) {
        const double s0 = static_cast<double>(stereo[f * 2u]) + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = std::max(1.0e-24, s1 * s1 + s2 * s2 - coeff * s1 * s2);
    return 10.0 * std::log10(power / (static_cast<double>(frames) * frames));
}

void testRepeatedOcclusionTogglesAndLateAdoption(const FmodFns& fmod) {
    constexpr int kRate = 24000;
    constexpr unsigned int kFrames = 512;
    fmod.resetCh();
    fmod.setRate(kRate);

    // Stone cavern with a solid dividing stone wall at x = 4 separating the listener
    // at (0.5, 2.6, 0.5) from the Jukebox music disc at (8.5, 2.0, 0.5).
    VoxelWorld world;
    for (int y = -2; y <= 8; ++y)
        for (int z = -6; z <= 6; ++z)
            world.set(4, y, z, 0.92f);

    void* const sys = fmod.system();
    void* const discCh = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xD15C01u));
    fmod.setCh3D(discCh, 8.5f, 2.0f, 0.5f, 0.0f, 0.0f, 0.0f);

    // Single playSound event for the 3-minute music disc: NEVER replayed below!
    audio::FmodSourceOcclusion::setArmed(true);
    expect(audio::FmodChannelTap::attach(sys, discCh, nullptr) != 0,
           "disc 3D channel tap attached once on playSound");
    expect(audio::FmodSourceOcclusion::attachIfArmed(sys, discCh),
           "disc 3D occlusion DSP attached once on playSound");
    audio::FmodSourceOcclusion::setListenerKinematics({0.5, 2.6, 0.5}, {}, 1.0);

    auto& fs = bedrock::FeatureState::instance();
    // Turn Doppler and Occlusion Volume OFF so toggling Occlusion reaches all-false
    // every single cycle (the exact state that previously called stop() and orphaned
    // the playing music disc!).
    fs.setDoppler(false);
    fs.setOcclusionVolume(false);
    fs.setSoundOcclusion(true);
    fs.setOcclusionLowpass(true);
    fs.setOcclusion(true);

    unsigned int streamCursor = 0;
    std::array<float, kFrames * 2> in{};
    std::array<float, kFrames * 2> out{};

    double cycle1HighAttenDb = 0.0;
    double cycle10HighAttenDb = 0.0;
    for (int cycle = 1; cycle <= 10; ++cycle) {
        // Toggle OFF: clearOcclusionTargets() + updateDoppler(false) (in-world path).
        fs.setOcclusion(false);
        const auto offModes = fs.get().occlusionModes();
        expect(!offModes.anyEnabled(), "all occlusion modes off during OFF half-cycle");
        audio::FmodSourceOcclusion::clearOcclusionTargets();
        float wetGain = 0.0f, wetCutoff = 0.0f;
        expect(audio::FmodSourceOcclusion::channelOcclusion(discCh, wetGain, wetCutoff) &&
                   wetGain == 1.0f && wetCutoff == 1.0f,
               "disc wet path restores unity after occlusion disabled");
        audio::FmodSourceOcclusion::updateDoppler(1.0 + cycle * 0.2, false);

        // Occlusion is now slewed on the mixer thread (75-115 ms) instead of snapped to
        // the published target, so clearing the targets no longer lands on bit-exact
        // unity within one 512-frame block. kFrames is 512 at kRate, so 24 blocks is
        // 24 * 512/rate ~= 0.51 s at 24 kHz - comfortably past the 95% point of the
        // 115 ms open tau. Block 1 is the ramping block; unity is required after that.
        constexpr int kSettleBlocks = 24;
        for (int b = 0; b < kSettleBlocks; ++b) {
            fillDiscChord(in.data(), kFrames, kRate, streamCursor);
            streamCursor += kFrames;
            expect(fmod.procChain(discCh, in.data(), out.data(), kFrames, 2) == 0,
                   "OFF half-cycle chain run succeeded");
        }
        double dryErr = 0.0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            const double d = static_cast<double>(out[i]) - in[i];
            dryErr += d * d;
        }
        expect(dryErr == 0.0,
               "OFF half-cycle reaches bit-exact unity passthrough with live slot kept");
        expect(audio::FmodSourceOcclusion::status().attachedSources == 1,
               "live music-disc channel remains tracked while Occlusion is toggled OFF");

        // Toggle ON (no replay, no set3DAttributes!): must immediately muffle again!
        fs.setOcclusion(true);
        const auto onModes = fs.get().occlusionModes();
        const auto cfg = fs.applyTo(spr::SoundPhysicsConfig{});
        audio::FmodSourceOcclusion::update(world, cfg, onModes);
        expect(audio::FmodSourceOcclusion::channelOcclusion(discCh, wetGain, wetCutoff) &&
                   wetGain < 0.5f && wetCutoff < 1.0f,
               "disc wall evaluation is available to wet path");
        spr::AcousticResult room{};
        room.sendGain.fill(0.8f);
        room.echoSendGain = 0.5f;
        const auto wet = spr::occludeWetSends(room, wetGain, wetCutoff);
        expect(wet.sendGain[0] < 0.4f && wet.echoSendGain < 0.25f,
               "disc wall attenuates pre-occlusion reverb and echo sends");
        audio::FmodSourceOcclusion::updateDoppler(1.1 + cycle * 0.2, false);

        // Allow the mixer-thread close envelope to settle to the stronger material
        // transmission target before measuring the steady-state wall response.
        constexpr int kOccludedSettleBlocks = 24;
        for (int b = 0; b < kOccludedSettleBlocks; ++b) {
            fillDiscChord(in.data(), kFrames, kRate, streamCursor);
            streamCursor += kFrames;
            expect(fmod.procChain(discCh, in.data(), out.data(), kFrames, 2) == 0,
                   "ON half-cycle chain run succeeded");
        }
        const double inHi = goertzelDb(in.data(), kFrames, kRate, 5200.0f);
        const double outHi = goertzelDb(out.data(), kFrames, kRate, 5200.0f);
        const double hiDropDb = inHi - outHi;
        if (cycle == 1) cycle1HighAttenDb = hiDropDb;
        if (cycle == 10) cycle10HighAttenDb = hiDropDb;
        expect(hiDropDb > 18.0,
               "ON half-cycle applies strong 1-wall lowpass muffling without disc replay");
    }
    std::fprintf(stderr,
                 "[disc-toggle] 10x Occlusion OFF/ON without replay: "
                 "cycle1_5.2kHz_drop=%.2f dB, cycle10_5.2kHz_drop=%.2f dB\n",
                 cycle1HighAttenDb, cycle10HighAttenDb);
    expect(std::abs(cycle1HighAttenDb - cycle10HighAttenDb) < 0.35,
           "cycle #10 occlusion matches cycle #1 within 0.35 dB");

    // 2. Also prove fallback late re-adoption across 5 FULL stop() cycles on the
    //    same already-playing disc: FmodChannelTap::forEachActiveChannel + adoptChannel
    //    hydrates the Jukebox's live 3D coords directly from FMOD get3DAttributes!
    fs.setOcclusionVolume(true);
    static void* s_sys = nullptr;
    s_sys = sys;
    for (int cycle = 1; cycle <= 5; ++cycle) {
        audio::FmodSourceOcclusion::stop();
        expect(audio::FmodSourceOcclusion::status().attachedSources == 0,
               "occlusion slots empty after forced stop");
        audio::FmodSourceOcclusion::setArmed(true);
        audio::FmodSourceOcclusion::setListenerKinematics({0.5, 2.6, 0.5}, {}, 5.0 + cycle);
        audio::FmodChannelTap::forEachActiveChannel(+[](void* ch) noexcept {
            audio::FmodSourceOcclusion::adoptChannel(s_sys, ch);
        });
        expect(audio::FmodSourceOcclusion::status().attachedSources == 1,
               "still-playing disc re-adopted from FmodChannelTap without replay");
        expect(audio::FmodSourceOcclusion::hasPendingInitialOcclusion(),
               "re-adopted disc hydrated live 3D coords from FMOD immediately");
        const auto cfg = fs.applyTo(spr::SoundPhysicsConfig{});
        audio::FmodSourceOcclusion::update(world, cfg, fs.get().occlusionModes());
        for (int b = 0; b < 3; ++b) {
            fillDiscChord(in.data(), kFrames, kRate, streamCursor);
            streamCursor += kFrames;
            expect(fmod.procChain(discCh, in.data(), out.data(), kFrames, 2) == 0,
                   "re-adopted disc chain run ok");
        }
        const double dropDb = goertzelDb(in.data(), kFrames, kRate, 5200.0f) -
                              goertzelDb(out.data(), kFrames, kRate, 5200.0f);
        expect(dropDb > 22.0,
               "re-adopted disc restores full lowpass + volume occlusion immediately");
    }

    fs.setDoppler(true);
    fs.setOcclusion(true);
    fs.setOcclusionVolume(true);
    fs.setSoundOcclusion(true);
    fs.setOcclusionLowpass(true);
    audio::FmodSourceOcclusion::stop();
    audio::FmodChannelTap::stop();
}

void testStreamingDiscMasterEfxAndStrictMenuNoEfx(const FmodFns& fmod) {
    constexpr int kRate = 24000;
    constexpr unsigned int kFrames = 512; // ~21.33 ms/block
    fmod.resetCh();
    fmod.setRate(kRate);
    audio::FmodSourceTap::resetUiGateForTest();
    audio::FmodMasterEfxBridge::setUiGateWindowMs(500);

    // Large enclosed stone cave generating rich Reverb + discrete canyon/cave Echo.
    VoxelWorld cave;
    cave.addShell(-24, -1, -24, 24, 20, 24, 0.92f);
    // Partial pillar between listener (0.5, 1.62, 0.5) and Jukebox (7.5, 1.5, 0.5)
    // so occlusion toggles meaningfully muffle the disc while cave EFX runs.
    for (int y = 0; y <= 4; ++y)
        for (int z = -2; z <= 2; ++z)
            cave.set(4, y, z, 0.92f);

    spr::RoomAcousticController ctrl;
    spr::RoomAcousticSnapshot snap{};
    for (int s = 0; s < 5; ++s) {
        snap = ctrl.step(cave, {0.5, 1.62, 0.5}, 1, 1.0 + 0.5 * s, 0.5);
    }
    expect(snap.valid && snap.reverbAuthorized && snap.echoAuthorized &&
               snap.acoustics.echoSendGain > 0.05f,
           "large cave authorizes both Reverb and Echo");

    void* const sys = fmod.system();
    audio::FmodMasterEfxBridge::publishRoomShape(
        snap.decaySeconds, snap.density, snap.gainHF);
    audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
    audio::FmodMasterEfxBridge::tick(sys, true, true, snap.environmentWet);
    expect(audio::FmodMasterEfxBridge::status().dspAttached,
           "master EFX bridge attached");

    // Start the 3D music disc ONCE at t = 0. We NEVER call noteWorld3DSoundForTest()
    // again for the entire test — proving zero disc replay is ever needed!
    void* const discCh = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xD15C02u));
    fmod.setCh3D(discCh, 7.5f, 1.5f, 0.5f, 0.0f, 0.0f, 0.0f);
    audio::FmodSourceOcclusion::setArmed(true);
    expect(audio::FmodChannelTap::attach(sys, discCh, nullptr) != 0,
           "music disc channel tap attached");
    expect(audio::FmodSourceOcclusion::attachIfArmed(sys, discCh),
           "music disc occlusion DSP attached");
    audio::FmodSourceOcclusion::setListenerKinematics({0.5, 1.62, 0.5}, {}, 2.0);
    audio::FmodSourceTap::noteWorld3DSoundForTest(); // single playSound at disc insert!

    auto& fs = bedrock::FeatureState::instance();
    auto refreshAcoustics = [&]() {
        audio::FmodMasterEfxBridge::publishRoomShape(
            snap.decaySeconds, snap.density, snap.gainHF);
        audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
        audio::FmodMasterEfxBridge::tick(sys, true, true, snap.environmentWet);
    };

    unsigned int streamCursor = 0;
    auto pumpMaster = [&](const std::array<float, kFrames * 2>& busIn,
                          std::array<float, kFrames * 2>& busOut) {
        const auto prev = audio::FmodMasterEfxBridge::status().processedBlocks;
        expect(fmod.procMaster(busIn.data(), busOut.data(), kFrames, 2) == 0,
               "master DSP process ok");
        for (int spin = 0; spin < 100; ++spin) {
            if (audio::FmodMasterEfxBridge::status().processedBlocks > prev) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    auto streamDiscBlocks = [&](int blocks, int sleepMs, double& outWetSq, double& outDrySq,
                                float ampScale = 1.0f) {
        outWetSq = 0.0;
        outDrySq = 0.0;
        std::array<float, kFrames * 2> raw{};
        std::array<float, kFrames * 2> chOut{};
        std::array<float, kFrames * 2> masterOut{};
        for (int b = 0; b < blocks; ++b) {
            if ((b % 16) == 0) refreshAcoustics();
            fillDiscChord(raw.data(), kFrames, kRate, streamCursor,
                          0.16f * ampScale, 0.12f * ampScale);
            streamCursor += kFrames;
            expect(fmod.procChain(discCh, raw.data(), chOut.data(), kFrames, 2) == 0,
                   "disc channel chain ok");
            pumpMaster(chOut, masterOut);
            for (std::size_t i = 0; i < masterOut.size(); ++i) {
                const double d = chOut[i];
                const double w = static_cast<double>(masterOut[i]) - d;
                outDrySq += d * d;
                outWetSq += w * w;
            }
            if (sleepMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
            }
        }
    };

    // Baseline: music disc playing in cave before any toggle.
    fs.setOcclusion(false);
    fs.setOcclusionVolume(false);
    audio::FmodSourceOcclusion::clearOcclusionTargets();
    double preWet = 0.0, preDry = 0.0;
    streamDiscBlocks(45, 0, preWet, preDry);
    streamDiscBlocks(25, 0, preWet, preDry);
    const double preWetDb = 10.0 * std::log10(std::max(preWet, 1.0e-12) / std::max(preDry, 1.0e-12));
    expect(preWet > 0.5 && preWetDb > -18.0,
           "baseline music disc has strong audible cave Reverb + Echo");

    // Simulate the user toggling Occlusion OFF and ON 6 times (3 full OFF+ON cycles)
    // across > 1.8 s WITH 2D UI clicks on every single toggle (pushing menuHoldSeconds
    // past 1.65 s so menuTailGain reaches 0.0!), WITHOUT EVER replaying the music disc!
    const auto bypassBefore = audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks;
    for (int toggle = 0; toggle < 6; ++toggle) {
        const bool occOn = (toggle % 2) == 1;
        fs.setOcclusion(occOn);
        fs.setOcclusionVolume(occOn);
        if (occOn) {
            const auto cfg = fs.applyTo(spr::SoundPhysicsConfig{});
            audio::FmodSourceOcclusion::update(cave, cfg, fs.get().occlusionModes());
        } else {
            audio::FmodSourceOcclusion::clearOcclusionTargets();
        }
        // UI click plays when toggling!
        audio::FmodSourceTap::noteUiSoundForTest();
        const auto b0 = audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks;
        double dummyW = 0.0, dummyD = 0.0;
        streamDiscBlocks(15, 20, dummyW, dummyD); // ~310 ms per toggle => ~1.86 s total
        const auto b1 = audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks;
        expect(b1 > b0, "every UI toggle click immediately activates UI input gate");
    }
    expect(audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks >= bypassBefore + 6,
           "all 6 UI toggle clicks were zero-gated at master input");

    // Keep streaming the SAME already-playing music disc past the 750 ms post-UI
    // click guard (NEVER calling noteWorld3DSoundForTest!): EFX MUST return at 100%!
    double recoverW = 0.0, recoverD = 0.0;
    streamDiscBlocks(42, 20, recoverW, recoverD); // ~860 ms -> crosses 750 ms guard cleanly
    // Measure steady post-toggle EFX with Occlusion ON, then also with Occlusion OFF
    // (same direct signal as baseline) to verify full cave Reverb + Echo recovery!
    double occPostWet = 0.0, occPostDry = 0.0;
    streamDiscBlocks(30, 0, occPostWet, occPostDry);
    expect(audio::FmodMasterEfxBridge::status().lastReverbSend > 0.15f &&
               audio::FmodMasterEfxBridge::status().lastEchoSend > 0.05f,
           "both Reverb and Echo sends fully restored after 6x Occlusion toggles");
    expect(occPostWet > 0.05,
           "occluded music disc has strong audible cave EFX after 6x toggles");

    // Verify a quiet 0.5 s musical rest between notes of the disc keeps the full cave
    // reverb tail alive (uiGateActive stays false — zero mid-song tail chop!).
    double restTailSq = 0.0, restDrySq = 0.0;
    streamDiscBlocks(24, 10, restTailSq, restDrySq, /*ampScale=*/0.0f);
    expect(!audio::FmodMasterEfxBridge::status().uiGateActive && restTailSq > 0.01,
           "quiet musical rest between disc notes keeps long cave reverb tail ringing");

    // Toggle Occlusion OFF one more time (7th toggle, no disc replay) and compare
    // steady wet/dry ratio directly against the pre-toggle baseline!
    fs.setOcclusion(false);
    fs.setOcclusionVolume(false);
    audio::FmodSourceOcclusion::clearOcclusionTargets();
    double postWet = 0.0, postDry = 0.0;
    streamDiscBlocks(35, 0, postWet, postDry);
    streamDiscBlocks(25, 0, postWet, postDry);
    const double postWetDb =
        10.0 * std::log10(std::max(postWet, 1.0e-12) / std::max(postDry, 1.0e-12));
    std::fprintf(stderr,
                 "[disc-toggle] streaming disc cave EFX after 6x toggles (0 replays): "
                 "pre=%.2f dB, post=%.2f dB, revSend=%.3f, echoSend=%.3f\n",
                 preWetDb, postWetDb,
                 audio::FmodMasterEfxBridge::status().lastReverbSend,
                 audio::FmodMasterEfxBridge::status().lastEchoSend);
    expect(std::abs(postWetDb - preWetDb) < 1.5,
           "post-toggle cave EFX matches pre-toggle baseline within 1.5 dB without replay");

    // =========================================================================
    // 4. IRONCLAD MENU NO-EFX VERIFICATION (with a live paused 3D music disc!)
    // =========================================================================
    // Player opens Pause/Settings Menu while the music disc is playing in a 30 s cave:
    // Bedrock plays a UI click and pauses the 3D music disc channel.
    audio::FmodSourceTap::noteUiSoundForTest();
    fmod.setChPaused(discCh, true);

    std::array<float, kFrames * 2> raw{};
    std::array<float, kFrames * 2> pausedDiscOut{};
    std::array<float, kFrames * 2> masterOut{};

    // Pre-menu cave reverb glides smoothly & monotonically to 0.0 (no abrupt cut).
    double fadeEarly = 0.0, fadeMid = 0.0, fadeLate = 0.0;
    for (int b = 0; b < 90; ++b) {
        if ((b % 20) == 0) refreshAcoustics();
        fillDiscChord(raw.data(), kFrames, kRate, streamCursor);
        expect(fmod.procChain(discCh, raw.data(), pausedDiscOut.data(), kFrames, 2) == 0,
               "paused disc chain ok");
        pumpMaster(pausedDiscOut, masterOut);
        double e = 0.0;
        for (float v : masterOut) e += static_cast<double>(v) * v;
        if (b >= 1 && b < 9) fadeEarly += e;
        if (b >= 22 && b < 30) fadeMid += e;
        if (b >= 55 && b < 63) fadeLate += e;
    }
    // Wait > 900 ms (well past the 500 ms window AND past the 750 ms stream guard!)
    // WITHOUT firing another UI click: pause menu session hold MUST stay 100% locked!
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    refreshAcoustics();
    for (int b = 0; b < 20; ++b) pumpMaster(pausedDiscOut, masterOut);

    // Inject loud Pause/Settings button clicks AND sustained 2D menu music:
    // MUST be bit-exact dry (0.000000 wet error) and leave 0.000000 Reverb/Echo tail!
    std::array<float, kFrames * 2> menuAudio{};
    double menuWetErr = 0.0;
    double menuPostTail = 0.0;
    for (int b = 0; b < 30; ++b) {
        fillDiscChord(menuAudio.data(), kFrames, kRate, static_cast<unsigned int>(b) * kFrames,
                      0.30f, 0.25f);
        pumpMaster(menuAudio, masterOut);
        for (std::size_t i = 0; i < masterOut.size(); ++i) {
            const double diff = static_cast<double>(masterOut[i]) - menuAudio[i];
            menuWetErr += diff * diff;
        }
    }
    const std::array<float, kFrames * 2> silence{};
    for (int b = 0; b < 40; ++b) {
        pumpMaster(silence, masterOut);
        for (float v : masterOut) menuPostTail += static_cast<double>(v) * v;
    }
    std::fprintf(stderr,
                 "[disc-toggle] pause-menu NO-EFX proof (after 900 ms idle): "
                 "fade(early=%.4f -> mid=%.4f -> late=%.4f), "
                 "menuWetErr=%.9f, menuPostTail=%.9f\n",
                 fadeEarly, fadeMid, fadeLate, menuWetErr, menuPostTail);
    expect(fadeEarly > 0.02 && fadeEarly > fadeMid && fadeMid > fadeLate,
           "pause-menu cave reverb tail still fades naturally and monotonically");
    expect(menuWetErr == 0.0 && menuPostTail == 0.0,
           "pause/settings clicks and 2D menu music get ZERO EFX (bit-exact 0.0)");

    // Now player clicks "Resume Game" (2D UI click + Bedrock unpauses the 3D disc,
    // still ZERO playSound replay!): Resume click stays dry, then disc EFX returns!
    audio::FmodSourceTap::noteUiSoundForTest();
    // Inject the Resume button click right on block 0: must be bit-exact dry!
    pumpMaster(menuAudio, masterOut);
    double resumeClickErr = 0.0;
    for (std::size_t i = 0; i < masterOut.size(); ++i) {
        const double diff = static_cast<double>(masterOut[i]) - menuAudio[i];
        resumeClickErr += diff * diff;
    }
    expect(resumeClickErr == 0.0, "Resume button click itself stays bit-exact dry");

    fmod.setChPaused(discCh, false);
    double unpauseWarmW = 0.0, unpauseWarmD = 0.0;
    streamDiscBlocks(42, 20, unpauseWarmW, unpauseWarmD); // crosses 750 ms post-Resume guard
    double resumedWet = 0.0, resumedDry = 0.0;
    streamDiscBlocks(35, 0, resumedWet, resumedDry);
    streamDiscBlocks(25, 0, resumedWet, resumedDry);
    const double resumedWetDb =
        10.0 * std::log10(std::max(resumedWet, 1.0e-12) / std::max(resumedDry, 1.0e-12));
    std::fprintf(stderr,
                 "[disc-toggle] post-Resume unpaused disc EFX (0 replays): wet=%.2f dB\n",
                 resumedWetDb);
    expect(std::abs(resumedWetDb - preWetDb) < 1.5,
           "unpaused music disc regains full cave Reverb + Echo after Resume without replay");

    // Save & Quit to Main Menu: full cleanup leaves Main Menu 100% bit-exact dry!
    audio::FmodSourceTap::noteUiSoundForTest();
    audio::FmodSourceOcclusion::stop();
    audio::FmodChannelTap::stop();
    audio::FmodSourceTap::clearWorldActivity();
    audio::FmodMasterEfxBridge::clearAcoustics();
    expect(audio::FmodSourceOcclusion::status().attachedSources == 0 &&
               audio::FmodChannelTap::status().activeTaps == 0 &&
               audio::FmodChannelTap::lastActiveAudioNs() == 0 &&
               audio::FmodSourceTap::lastWorld3DSoundNs() == 0,
           "world exit clears all per-source slots, taps, and world timestamps");
    for (int b = 0; b < 170; ++b) pumpMaster(silence, masterOut);
    double mainMenuErr = 0.0;
    for (int b = 0; b < 20; ++b) {
        pumpMaster(menuAudio, masterOut);
        for (std::size_t i = 0; i < masterOut.size(); ++i) {
            const double diff = static_cast<double>(masterOut[i]) - menuAudio[i];
            mainMenuErr += diff * diff;
        }
    }
    expect(mainMenuErr == 0.0, "Main Menu stays 100% bit-exact dry after world exit");

    fs.setOcclusion(true);
    fs.setOcclusionVolume(true);
    fs.setDoppler(true);
    audio::FmodMasterEfxBridge::stop();
    audio::FmodSourceTap::resetUiGateForTest();
}

} // namespace

int main() {
#if defined(SPZR_NEWER_SUPPORT)
    expect(spzr::version::Version == "0.2.0.0-mc26.60+",
           "Newer Support version string is 0.2.0.0-mc26.60+");
    expect(spzr::version::Name == "SPZR Newer Support",
           "Newer Support name is SPZR Newer Support");
#else
    expect(spzr::version::Version == "0.2.0.0",
           "version string is 0.2.0.0");
#endif

    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        std::fprintf(stderr, "FAIL: could not dlopen fake libfmod.so: %s\n", dlerror());
        return 1;
    }
    FmodFns fmod{};
    fmod.system = reinterpret_cast<decltype(fmod.system)>(dlsym(lib, "fakeFmodSystem"));
    fmod.setRate = reinterpret_cast<decltype(fmod.setRate)>(dlsym(lib, "fakeFmodSetSampleRate"));
    fmod.procChain =
        reinterpret_cast<decltype(fmod.procChain)>(dlsym(lib, "fakeFmodProcessChannelChain"));
    fmod.procMaster =
        reinterpret_cast<decltype(fmod.procMaster)>(dlsym(lib, "fakeFmodProcessMaster"));
    fmod.setCh3D = reinterpret_cast<decltype(fmod.setCh3D)>(dlsym(lib, "fakeFmodSetChannel3D"));
    fmod.setChPaused =
        reinterpret_cast<decltype(fmod.setChPaused)>(dlsym(lib, "fakeFmodSetChannelPaused"));
    fmod.resetCh = reinterpret_cast<decltype(fmod.resetCh)>(dlsym(lib, "fakeFmodResetChannels"));
    if (!fmod.system || !fmod.setRate || !fmod.procChain || !fmod.procMaster ||
        !fmod.setCh3D || !fmod.setChPaused || !fmod.resetCh) {
        std::fprintf(stderr, "FAIL: missing fake FMOD entry points\n");
        dlclose(lib);
        return 1;
    }

    testRepeatedOcclusionTogglesAndLateAdoption(fmod);
    testStreamingDiscMasterEfxAndStrictMenuNoEfx(fmod);

    dlclose(lib);
    if (g_failures == 0) {
        std::fprintf(stderr, "[disc-toggle] ALL streaming-disc toggle & menu-no-EFX tests PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "[disc-toggle] %d check(s) FAILED\n", g_failures);
    return 1;
}
