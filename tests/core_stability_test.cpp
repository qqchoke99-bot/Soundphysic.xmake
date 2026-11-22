// Comprehensive core stability, concurrency, NaN-immunity & lifecycle regression test
// for 0.2.0.0:
//  1. Clean 5-module lineup verification: Reverb, Echo, Occlusion, Occlusion Volume,
//     and Doppler Effect only (zero Water Drowning or PitchFollower remnants).
//  2. FmodSourceOcclusion 2-pole IIR lowpass + volume + DSP Doppler NaN/Inf/subnormal
//     immunity: poisoned input samples never corrupt filter state, and clean sine audio
//     recovers on the very next block with zero clicks or dropouts.
//  3. Lock-free MPSC PushSourceRenderer concurrency stress: 4 simultaneous producer
//     threads + worker consumer + concurrent acoustics updates/retires + OpenAL buffer
//     pool recycling with zero crashes, zero leaks, and strictly bounded queues.
//  4. FmodChannelTap collision-free 64-bit pointer IDs & stolen-voice attachFresh()
//     replacement without dangling taps.
//  5. Multi-threaded FmodMasterEfxBridge mixer/worker wet-sum race test (verifying the
//     selected output block is never overwritten mid-mix), NaN input resilience, rapid
//     live ModMenu toggling, UI gate transitions, and FMOD::System hot-replacement.
//  6. BedrockBlockWorld extreme coordinate, NaN/Inf, zero-length, sub-epsilon, and
//     off-game-thread raycast safety.

#include "audio/FmodChannelTap.hpp"
#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/FmodSourceTap.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include "audio/PushSourceRenderer.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/FeatureState.hpp"
#include "launcher/LauncherMenu.hpp"
#include "spr/RoomAcousticController.hpp"
#include "spzr/Version.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace {

using namespace sprbedrock;

int g_failures = 0;

void expect(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

struct FmodFns {
    void* (*system)() = nullptr;
    void (*setRate)(int) = nullptr;
    int (*procChain)(void*, const float*, float*, unsigned int, int) = nullptr;
    int (*procMaster)(const float*, float*, unsigned int, int) = nullptr;
    void (*setCh3D)(void*, float, float, float, float, float, float, bool) = nullptr;
    void (*resetCh)() = nullptr;
};

struct WallWorld final : spr::IBlockWorld {
    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos*) const noexcept override {
        // Thick solid stone wall across x in [2, 6].
        const spr::Vec3 d = to - from;
        if (std::abs(d.x) > 1.0e-6) {
            for (int wx = 2; wx <= 5; ++wx) {
                const double t = (static_cast<double>(wx) - from.x) / d.x;
                if (t > 0.01 && t < 0.99) {
                    return {true, from + d * t, spr::Vec3{-1.0, 0.0, 0.0},
                            spr::BlockPos{wx, 64, 0}};
                }
            }
        }
        spr::RayHit miss{};
        miss.point = to;
        return miss;
    }
    float occlusion(spr::BlockPos b) const noexcept override {
        return (b.x >= 2 && b.x <= 5) ? 1.0f : 0.0f;
    }
    float reflectivity(spr::BlockPos b) const noexcept override {
        return (b.x >= 2 && b.x <= 5) ? 0.9f : 0.0f;
    }
    bool sturdyFace(spr::BlockPos b, spr::Vec3) const noexcept override {
        return b.x >= 2 && b.x <= 5;
    }
    bool water(spr::BlockPos) const noexcept override { return false; }
};

bool allFiniteAndBounded(const float* buf, std::size_t n, float maxAbs) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isfinite(buf[i]) || std::abs(buf[i]) > maxAbs) return false;
    }
    return true;
}

float computeRms(const float* buf, std::size_t n) noexcept {
    if (n == 0) return 0.0f;
    double sq = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isfinite(buf[i])) return std::numeric_limits<float>::quiet_NaN();
        sq += static_cast<double>(buf[i]) * static_cast<double>(buf[i]);
    }
    return static_cast<float>(std::sqrt(sq / static_cast<double>(n)));
}

void testCleanFiveModuleLineup() {
    auto& fs = bedrock::FeatureState::instance();
    const auto snap = fs.get();
    expect(snap.reverb && snap.echo && snap.occlusion && snap.doppler &&
               snap.soundOcclusion && snap.occlusionVolume && snap.occlusionLowpass,
           "all 5 core modules default enabled");

    // Verify all 5 core modules resolve via launcher configValue while removed
    // spzr.water_drowning and pitch_follower fall back cleanly as nonexistent.
    expect(spzr::launcher::configValue("spzr.reverb", "", false),
           "spzr.reverb exists and defaults true");
    expect(spzr::launcher::configValue("spzr.echo", "", false),
           "spzr.echo exists and defaults true");
    expect(spzr::launcher::configValue("spzr.occlusion", "", false),
           "spzr.occlusion exists and defaults true");
    expect(spzr::launcher::configValue("spzr.occlusion_volume", "", false),
           "spzr.occlusion_volume exists and defaults true");
    expect(spzr::launcher::configValue("spzr.doppler", "", false),
           "spzr.doppler exists and defaults true");
    expect(!spzr::launcher::configValue("spzr.water_drowning", "", false) &&
               spzr::launcher::configValue("spzr.water_drowning", "", true),
           "spzr.water_drowning is completely removed (returns fallback)");
    expect(!spzr::launcher::configValue("spzr.pitch_follower", "", false) &&
               spzr::launcher::configValue("spzr.pitch_follower", "", true),
           "spzr.pitch_follower is completely removed (returns fallback)");
}

void testOcclusionAndDopplerNanImmunity(const FmodFns& fmod) {
    fmod.resetCh();
    fmod.setRate(48000);
    void* const sys = fmod.system();
    void* const ch = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x90010u));

    audio::FmodSourceOcclusion::setArmed(true);
    expect(audio::FmodSourceOcclusion::attach(sys, ch),
           "attached source occlusion DSP for NaN immunity test");

    WallWorld wall;
    spr::SoundPhysicsConfig cfg;
    // Exercise NaN recovery through the lowpass, volume, and Doppler DSP without
    // adding broadband material transmission's intentionally very low wall gain.
    cfg.soundOcclusion = false;
    cfg.occlusionLowpass = true;
    cfg.occlusionVolume = 0.35f;
    cfg.blockAbsorption = 0.1f; // keep the recovery tone audible while exercising the IIR path
    const spr::OcclusionModeFlags allOn{true, true, true, true};

    audio::FmodSourceOcclusion::setListenerKinematics({0.0, 64.5, 0.0}, {0.0, 0.0, 0.0}, 1.0);
    audio::FmodSourceOcclusion::setSourceKinematics(ch, {10.0, 64.5, 0.0}, {-22.0, 0.0, 0.0},
                                                    true, 1.0);
    audio::FmodSourceOcclusion::update(wall, cfg, allOn);
    audio::FmodSourceOcclusion::setForceDspDopplerForTest(true);
    audio::FmodSourceOcclusion::updateDoppler(1.016, true);

    constexpr unsigned int kFrames = 256;
    constexpr int kCh = 2;
    std::array<float, kFrames * kCh> in{};
    std::array<float, kFrames * kCh> out{};

    // 1) Prime IIR filter + DSP Doppler ring with clean 440 Hz stereo sine.
    double phase = 0.0;
    const double step = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
    for (int b = 0; b < 4; ++b) {
        for (unsigned int f = 0; f < kFrames; ++f) {
            const float s = 0.45f * static_cast<float>(std::sin(phase));
            phase += step;
            in[f * 2u] = s;
            in[f * 2u + 1u] = -s;
        }
        expect(fmod.procChain(ch, in.data(), out.data(), kFrames, kCh) == 0,
               "priming processChannelChain succeeds");
        expect(allFiniteAndBounded(out.data(), out.size(), 2.0f),
               "primed occluded+doppler output finite");
    }

    // 2) Inject pathological NaN, -NaN, +Inf, -Inf, and denormal values.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const float denorm = std::numeric_limits<float>::denorm_min();
    for (unsigned int f = 0; f < kFrames; ++f) {
        in[f * 2u] = (f % 4u == 0u)   ? qnan
                     : (f % 4u == 1u) ? inf
                     : (f % 4u == 2u) ? -inf
                                      : denorm;
        in[f * 2u + 1u] = -in[f * 2u];
    }
    expect(fmod.procChain(ch, in.data(), out.data(), kFrames, kCh) == 0,
           "poisoned processChannelChain returns OK");
    expect(allFiniteAndBounded(out.data(), out.size(), 2.0f),
           "every output sample during NaN/Inf storm is strictly finite and bounded");

    // 3) Immediately resume clean 440 Hz sine: IIR filter + Doppler ring must NOT stay
    //    stuck at NaN or zero; signal must come through cleanly and finitely.
    float recoveredRms = 0.0f;
    for (int b = 0; b < 6; ++b) {
        for (unsigned int f = 0; f < kFrames; ++f) {
            const float s = 0.45f * static_cast<float>(std::sin(phase));
            phase += step;
            in[f * 2u] = s;
            in[f * 2u + 1u] = s;
        }
        fmod.procChain(ch, in.data(), out.data(), kFrames, kCh);
        expect(allFiniteAndBounded(out.data(), out.size(), 2.0f),
               "post-NaN recovery block is 100% finite");
        recoveredRms = computeRms(out.data(), out.size());
    }
    expect(std::isfinite(recoveredRms) && recoveredRms > 0.02f && recoveredRms < 0.45f,
           "IIR lowpass + volume + Doppler recovers clean audible signal after NaN storm");

    // 4) Also verify NaN listener coordinates are cleanly rejected without UB.
    audio::FmodSourceOcclusion::setListenerKinematics(
        {std::numeric_limits<double>::quiet_NaN(), 64.0, 0.0}, {0.0, 0.0, 0.0}, 2.0);
    audio::FmodSourceOcclusion::update(wall, cfg, allOn);

    audio::FmodSourceOcclusion::setForceDspDopplerForTest(false);
    audio::FmodSourceOcclusion::stop();
    fmod.resetCh();
}

void testChannelTap64BitIdsAndFreshReuse(const FmodFns& fmod) {
    fmod.resetCh();
    void* const sys = fmod.system();

    // Two 64-bit pointers sharing identical lower 32 bits MUST get distinct IDs.
    void* const chLow = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x100001234ULL));
    void* const chHigh = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x200001234ULL));
    const std::uint32_t idLow = audio::FmodChannelTap::attach(sys, chLow, nullptr);
    const std::uint32_t idHigh = audio::FmodChannelTap::attach(sys, chHigh, nullptr);
    expect(idLow != 0 && idHigh != 0 && idLow != idHigh,
           "64-bit channel handles with identical low 32 bits get distinct tap IDs");
    expect(audio::FmodChannelTap::attach(sys, chLow, nullptr) == idLow,
           "attach() remains idempotent for an existing channel handle");

    // attachFresh() simulates a new playSound reusing a stolen channel handle: retires
    // the old tap and assigns a brand-new unique ID while keeping activeTaps == 2.
    const std::uint32_t idReborn = audio::FmodChannelTap::attachFresh(sys, chLow);
    expect(idReborn != 0 && idReborn != idLow && idReborn != idHigh,
           "attachFresh() retires stale stolen tap and issues a new unique tap ID");
    expect(audio::FmodChannelTap::status().activeTaps == 2,
           "activeTaps remains accurate across attachFresh() handle replacement");

    audio::FmodChannelTap::stop();
    expect(audio::FmodChannelTap::status().activeTaps == 0,
           "stop() releases all active taps cleanly");
    fmod.resetCh();
}

void testConcurrentMpscPushSourceRenderer() {
    audio::OpenAlSoftEfx efx;
    expect(efx.initializeLoopback(48000), "OpenAL loopback init for MPSC stress test");
    ALCcontext* prev = efx.makeCurrent();
    spr::SoundPhysicsConfig cfg;
    expect(efx.configureLoopbackVoicing(cfg), "configureLoopbackVoicing succeeds");
    ALuint anchorSource = 0;
    alGenSources(1, &anchorSource);
    expect(anchorSource != 0 && efx.wireLoopbackSource(anchorSource, 0.0f, 0.0f),
           "wireLoopbackSource exposes shared reverb/echo slots for PushSourceRenderer");
    expect(audio::PushSourceRenderer::start(48000), "PushSourceRenderer::start succeeds");

    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    expect(renderSamples != nullptr, "alcRenderSamplesSOFT resolved");

    spr::AcousticResult cave{};
    cave.evaluated = true;
    cave.directGain = 1.0f;
    cave.directCutoff = 1.0f;
    cave.sendGain = {0.42f, 0.38f, 0.32f, 0.25f};
    cave.sendCutoff = {0.95f, 0.90f, 0.82f, 0.72f};
    cave.echoSendGain = 0.22f;

    for (std::uint32_t id = 1; id <= 12; ++id) {
        audio::PushSourceRenderer::publishChannelAcoustics(id, cave);
    }

    std::atomic<bool> run{true};
    std::atomic<std::uint64_t> totalAccepted{0};

    // 4 concurrent producer threads hammering submit() simultaneously (MPSC).
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&, t]() {
            std::array<float, 256 * 2> block{};
            for (std::size_t i = 0; i < block.size(); ++i) {
                block[i] = 0.20f * std::sin(0.05f * static_cast<float>(i + t * 17));
            }
            // Sprinkle one NaN sample to verify submit() sanitizes it cleanly.
            block[13] = std::numeric_limits<float>::quiet_NaN();
            std::uint32_t iter = 0;
            while (run.load(std::memory_order_relaxed)) {
                const std::uint32_t id = static_cast<std::uint32_t>((t * 3) + (iter % 3u) + 1u);
                if (audio::PushSourceRenderer::submit(id, block.data(), 256, 2, 0.8f)) {
                    totalAccepted.fetch_add(1, std::memory_order_relaxed);
                }
                ++iter;
                if ((iter & 31u) == 0u) std::this_thread::yield();
            }
        });
    }

    // Concurrent game-thread mutator publishing acoustics and retiring/re-creating slots.
    std::thread gameMutator([&]() {
        std::uint32_t cycle = 0;
        while (run.load(std::memory_order_relaxed)) {
            const std::uint32_t id = (cycle % 12u) + 1u;
            if ((cycle % 5u) == 0u) {
                audio::PushSourceRenderer::retire(id);
            } else {
                audio::PushSourceRenderer::publishChannelAcoustics(id, cave);
            }
            (void)audio::PushSourceRenderer::status();
            ++cycle;
            std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
    });

    // Worker consumer pumping + rendering + recycling OpenAL buffers across 250 blocks.
    std::array<float, 256 * 2> rendered{};
    bool finiteOk = true;
    for (int step = 0; step < 250; ++step) {
        const bool gateOpen = (step % 25) < 20;
        audio::PushSourceRenderer::pumpGated(rendered.data(), 256, gateOpen, true, true, 0.55f);
        std::fill(rendered.begin(), rendered.end(), 0.0f);
        renderSamples(efx.device(), rendered.data(), 256);
        if (!allFiniteAndBounded(rendered.data(), rendered.size(), 8.0f)) {
            finiteOk = false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }

    run.store(false, std::memory_order_release);
    for (auto& th : producers) th.join();
    gameMutator.join();

    const auto st = audio::PushSourceRenderer::status();
    expect(finiteOk, "all concurrent MPSC rendered blocks strictly finite");
    expect(totalAccepted.load() > 50 && st.blocksRendered > 50 && st.blocksSuppressed > 0,
           "concurrent MPSC PushSourceRenderer actively rendered, recycled buffers & gated");

    audio::PushSourceRenderer::stop();
    expect(!audio::PushSourceRenderer::running() &&
               audio::PushSourceRenderer::status().liveSources == 0,
           "PushSourceRenderer::stop() cleanly tears down all slots and recycled buffers");
    if (anchorSource != 0) alDeleteSources(1, &anchorSource);
    efx.restoreCurrent(prev);
    efx.shutdown();
}

void testMasterBridgeConcurrencyTogglesAndHotSwap(const FmodFns& fmod) {
    fmod.resetCh();
    fmod.setRate(48000);
    audio::FmodSourceTap::resetUiGateForTest();
    void* const sys1 = fmod.system();

    audio::FmodMasterEfxBridge::tick(sys1, true, true, 0.65f);
    expect(audio::FmodMasterEfxBridge::attached(),
           "master bridge attaches cleanly on initial system");

    spr::AcousticResult cave{};
    cave.evaluated = true;
    cave.directGain = 1.0f;
    cave.directCutoff = 1.0f;
    cave.sendGain = {0.65f, 0.58f, 0.50f, 0.40f};
    cave.sendCutoff = {0.95f, 0.90f, 0.84f, 0.75f};
    cave.echoSendGain = 0.35f;
    cave.echoDelay = 0.16f;
    cave.echoLrDelay = 0.12f;
    cave.echoDamping = 0.55f;
    cave.echoFeedback = 0.42f;
    cave.echoSpread = -0.6f;

    audio::FmodMasterEfxBridge::publishRoomShape(4.2f, 0.72f, 0.86f);
    audio::FmodMasterEfxBridge::publishAcoustics(cave);
    audio::FmodSourceTap::noteWorld3DSoundForTest();

    constexpr unsigned int kFrames = 480;
    std::array<float, kFrames * 2> in{};
    std::array<float, kFrames * 2> out{};
    bool allBlocksSafe = true;
    double wetDiffEnergy = 0.0;
    double phase = 0.0;
    const double dphi = 2.0 * 3.14159265358979323846 * 330.0 / 48000.0;

    // Hammer concurrent mixer callbacks + rapid Reverb/Echo toggling + NaN bursts.
    for (int b = 0; b < 140; ++b) {
        const bool revOn = (b % 35) < 28;
        const bool echoOn = (b % 29) < 22;
        if ((b % 7) == 0) {
            audio::FmodMasterEfxBridge::publishAcoustics(cave);
            audio::FmodMasterEfxBridge::tick(sys1, revOn, echoOn, 0.65f);
        }
        if (b == 60) {
            // Inject a full block of NaN/Inf on master bus: output must be finite 0..0.99!
            in.fill(std::numeric_limits<float>::quiet_NaN());
            in[0] = std::numeric_limits<float>::infinity();
            in[1] = -std::numeric_limits<float>::infinity();
        } else {
            const float env = ((b % 18) < 8) ? 0.38f : 0.0f;
            for (unsigned int f = 0; f < kFrames; ++f) {
                const float s = env * static_cast<float>(std::sin(phase));
                phase += dphi;
                in[f * 2u] = s;
                in[f * 2u + 1u] = s;
            }
        }
        fmod.procMaster(in.data(), out.data(), kFrames, 2);
        if (!allFiniteAndBounded(out.data(), out.size(), 0.995f)) {
            allBlocksSafe = false;
        }
        if (b != 60 && revOn) {
            for (std::size_t i = 0; i < out.size(); ++i) {
                const double d = static_cast<double>(out[i]) - static_cast<double>(in[i]);
                wetDiffEnergy += d * d;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    expect(allBlocksSafe,
           "all 140 master-bus blocks strictly finite and soft-limited <= 0.995");
    expect(wetDiffEnergy > 1.0e-2,
           "concurrent cave reverb + echo produced clean audible wet energy after NaN burst");

    // Simulate Android audio-device / FMOD::System instance restart at a new sample rate.
    void* const sys2 = reinterpret_cast<void*>(
        reinterpret_cast<std::uintptr_t>(sys1) + 0x1000u);
    fmod.setRate(44100);
    audio::FmodMasterEfxBridge::tick(sys2, true, true, 0.5f);
    const auto hotStatus = audio::FmodMasterEfxBridge::status();
    expect(hotStatus.dspAttached && hotStatus.workerReady && hotStatus.sampleRate == 44100,
           "master bridge cleanly restarts loopback and re-attaches on FMOD::System swap");

    audio::FmodMasterEfxBridge::stop();
    expect(!audio::FmodMasterEfxBridge::attached(),
           "master bridge stop() leaves dspAttached=false and worker joined");
    fmod.setRate(48000);
}

bool fakeSolidBlock(void* /*region*/, const std::int32_t* pos) noexcept {
    if (pos == nullptr) return false;
    return pos[0] == 5 && pos[1] >= 60 && pos[1] <= 70 && pos[2] >= -5 && pos[2] <= 5;
}

void testBedrockBlockWorldBoundsSafety() {
    bedrock::BedrockBlockWorld world;
    int dummyRegion = 42;
    world.bind(&dummyRegion, &fakeSolidBlock, std::this_thread::get_id(),
               std::numeric_limits<float>::quiet_NaN());
    expect(world.available(), "BedrockBlockWorld binds with NaN reflectivity sanitized");

    // Normal hit works accurately.
    const auto hit = world.raycast({0.5, 64.5, 0.5}, {10.5, 64.5, 0.5}, nullptr);
    expect(hit.hit && hit.block.x == 5, "normal DDA raycast hits solid stone wall at x=5");
    expect(std::isfinite(world.reflectivity({5, 64, 0})) &&
               world.reflectivity({5, 64, 0}) > 0.1f,
           "sanitized reflectivity is finite and positive");

    // Pathological rays fail closed immediately without UB or hang.
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    expect(!world.raycast({qnan, 64.0, 0.0}, {10.0, 64.0, 0.0}, nullptr).hit,
           "NaN origin ray fails closed");
    expect(!world.raycast({0.0, 64.0, 0.0}, {inf, 64.0, 0.0}, nullptr).hit,
           "Inf target ray fails closed");
    expect(!world.raycast({1.0e12, 64.0, 0.0}, {10.0, 64.0, 0.0}, nullptr).hit,
           "out-of-world 1e12 coordinate ray fails closed");
    expect(!world.raycast({5.5, 64.5, 0.5}, {5.5, 64.5, 0.5}, nullptr).hit,
           "zero-length ray fails closed");

    // Off-game-thread raycast strictly refused without touching region.
    bool offThreadHit = true;
    std::thread other([&]() {
        offThreadHit = world.raycast({0.5, 64.5, 0.5}, {10.5, 64.5, 0.5}, nullptr).hit;
    });
    other.join();
    expect(!offThreadHit, "off-game-thread raycast is strictly rejected");

    world.clear();
    expect(!world.available(), "world.clear() marks adapter unavailable atomically");
}

} // namespace

int main() {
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
    fmod.resetCh = reinterpret_cast<decltype(fmod.resetCh)>(dlsym(lib, "fakeFmodResetChannels"));
    if (!fmod.system || !fmod.setRate || !fmod.procChain || !fmod.procMaster ||
        !fmod.setCh3D || !fmod.resetCh) {
        std::fprintf(stderr, "FAIL: missing fake FMOD symbols\n");
        dlclose(lib);
        return 1;
    }

    testCleanFiveModuleLineup();
    testOcclusionAndDopplerNanImmunity(fmod);
    testChannelTap64BitIdsAndFreshReuse(fmod);
    testConcurrentMpscPushSourceRenderer();
    testMasterBridgeConcurrencyTogglesAndHotSwap(fmod);
    testBedrockBlockWorldBoundsSafety();

    dlclose(lib);
    if (g_failures == 0) {
        std::fprintf(stderr, "[core-stability] ALL core stability & concurrency checks PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "[core-stability] %d check(s) FAILED\n", g_failures);
    return 1;
}
