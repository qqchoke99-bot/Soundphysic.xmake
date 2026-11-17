// Real OpenAL Soft ALC_SOFT_loopback + fake FMOD + RoomAcousticController end-to-end
// integration test verifying:
//   1. Default-silent engine attach (initialized & ready, bit-exact dry audio, zero wet).
//   2. Invalid / unevaluated / NaN / negative acoustic publication rejection.
//   3. World-driven room activation (cave vs small room real rendered tail scaling,
//      zero dry gain inflation / zero duplicated dry transient).
//   4. Permission withdrawal on cave exit: immediate stop of new wet input (outdoor
//      impulses stay 100% dry), existing tail preserved through the bounded 3.0 s window,
//      smooth fade across 200 ms to exact 0.0.
//   5. Echo-only open cliff/canyon reflection (discrete delayed OpenAL Echo arrival with
//      zero reverb wash, including reverb=false / echo=true).
//   6. Independent reverb & echo feature toggles and immediate silence when both off.
//   7. Automatic stale-measurement expiry (>= 2 s without refresh).
//   8. Clean stop() + fresh restart with zero inherited permission.

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceTap.hpp"
#include "spr/RoomAcousticController.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace sprbedrock;

namespace {

using GetSystemFn = void* (*)();
using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);

constexpr unsigned int kFrames = 512; // ~10.67 ms at 48 kHz
int g_failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[gate-int] FAIL: %s\n", what);
        ++g_failures;
    }
}

struct PacedMixer {
    ProcessFn process = nullptr;

    // Pushes one stereo block in lockstep with the loopback worker and returns the
    // energy of the pure wet residual (out - in).
    double step(const std::array<float, kFrames * 2>& in,
                std::array<float, kFrames * 2>& out) const {
        const auto before = audio::FmodMasterEfxBridge::status().processedBlocks;
        out.fill(0.0f);
        process(in.data(), out.data(), kFrames, 2);
        for (int spin = 0; spin < 250; ++spin) {
            if (audio::FmodMasterEfxBridge::status().processedBlocks > before) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        double residual = 0.0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            const double diff = static_cast<double>(out[i]) - static_cast<double>(in[i]);
            residual += diff * diff;
        }
        return residual;
    }

    double runSilence(int blocks) const {
        std::array<float, kFrames * 2> zero{};
        std::array<float, kFrames * 2> out{};
        double sum = 0.0;
        for (int i = 0; i < blocks; ++i) sum += step(zero, out);
        return sum;
    }

    double runBurst(float amp, int burstBlocks = 2) const {
        std::array<float, kFrames * 2> burst{};
        std::array<float, kFrames * 2> out{};
        double sum = 0.0;
        for (int b = 0; b < burstBlocks; ++b) {
            for (unsigned int f = 0; f < kFrames; ++f) {
                const float s = amp * std::sin(0.27f * static_cast<float>(f + b * kFrames));
                burst[f * 2] = s;
                burst[f * 2 + 1] = s;
            }
            sum += step(burst, out);
        }
        return sum;
    }
};

// Minimal box/open/cliff world so RoomAcousticController drives the live OpenAL bridge.
class SceneWorld final : public spr::IBlockWorld {
public:
    enum class Kind { OpenField, Cliff, SmallWoodRoom, LargeStoneCavern };
    Kind kind = Kind::OpenField;

    float cell(spr::BlockPos p) const noexcept {
        switch (kind) {
            case Kind::OpenField:
                return p.y <= 0 ? 0.35f : 0.0f;
            case Kind::Cliff:
                if (p.y <= 0) return 0.35f;
                if (p.x >= 26 && p.y <= 32 && std::abs(p.z) <= 50) return 1.50f;
                return 0.0f;
            case Kind::SmallWoodRoom:
                return (p.y <= 0 || p.y >= 5 || std::abs(p.x) >= 4 || std::abs(p.z) >= 4)
                           ? 0.40f : 0.0f;
            case Kind::LargeStoneCavern:
                return (p.y <= 0 || p.y >= 65 || std::abs(p.x) >= 52 || std::abs(p.z) >= 52)
                           ? 1.50f : 0.0f;
        }
        return 0.0f;
    }

    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos* ignore) const noexcept override {
        spr::RayHit miss{false, to, {}, {}};
        const spr::Vec3 d = to - from;
        spr::BlockPos c{static_cast<int>(std::floor(from.x)),
                        static_cast<int>(std::floor(from.y)),
                        static_cast<int>(std::floor(from.z))};
        const int sx = (d.x > 0) - (d.x < 0);
        const int sy = (d.y > 0) - (d.y < 0);
        const int sz = (d.z > 0) - (d.z < 0);
        const double inf = 1.0e30;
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
        spr::Vec3 n{};
        for (int i = 0; i < 512 && t <= 1.0; ++i) {
            if ((!ignore || c.x != ignore->x || c.y != ignore->y || c.z != ignore->z) &&
                cell(c) > 0.0f) {
                return {true, from + d * std::clamp(t, 0.0, 1.0), n, c};
            }
            if (tmx <= tmy && tmx <= tmz) { t = tmx; tmx += tdx; c.x += sx; n = {double(-sx),0,0}; }
            else if (tmy <= tmz)          { t = tmy; tmy += tdy; c.y += sy; n = {0,double(-sy),0}; }
            else                          { t = tmz; tmz += tdz; c.z += sz; n = {0,0,double(-sz)}; }
        }
        return miss;
    }
    float reflectivity(spr::BlockPos b) const noexcept override { return cell(b); }
    bool sturdyFace(spr::BlockPos b, spr::Vec3) const noexcept override { return cell(b) > 0.0f; }
    bool water(spr::BlockPos) const noexcept override { return false; }
    float occlusion(spr::BlockPos b) const noexcept override { return cell(b) > 0.0f ? 0.5f : 0.0f; }
};

void attachDefaultSilent(void* sys) {
    audio::FmodMasterEfxBridge::setUiGateWindowMs(0);
    for (int i = 0; i < 400 && !audio::FmodMasterEfxBridge::attached(); ++i) {
        audio::FmodMasterEfxBridge::tick(sys, true, true, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void applySnapshot(void* sys, const spr::RoomAcousticSnapshot& s,
                   bool reverb = true, bool echo = true) {
    if (s.reverbAuthorized && s.decaySeconds > 0.0f)
        audio::FmodMasterEfxBridge::publishRoomShape(s.decaySeconds, s.density, s.gainHF);
    audio::FmodMasterEfxBridge::publishAcoustics(s.acoustics);
    audio::FmodMasterEfxBridge::tick(sys, reverb, echo, s.environmentWet);
}

} // namespace

int main(int argc, char** argv) {
    const std::string suite = argc > 1 ? argv[1] : "core";

    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        std::fprintf(stderr, "[gate-int] fake FMOD runtime failed to load\n");
        return 1;
    }
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    if (!getSystem || !process) {
        dlclose(library);
        return 1;
    }
    void* sys = getSystem();
    PacedMixer mixer{process};

    if (suite == "core") {
        attachDefaultSilent(sys);
        const auto init = audio::FmodMasterEfxBridge::status();
        expect(init.workerReady && init.dspAttached && init.reverbWired && init.echoWired,
               "EFX engine initializes ready and wired");
        expect(!init.inputPermitted && init.outputPermission == 0.0f &&
                   init.commandedWet == 0.0f,
               "EFX engine starts default-silent (ready != audible)");

        // 1. Default-silent startup + invalid publications produce exact 0.0 wet residual.
        double leak = mixer.runBurst(0.75f, 3) + mixer.runSilence(12);
        expect(leak == 0.0, "startup without world acoustics preserves bit-exact dry signal");

        spr::AcousticResult bad{};
        bad.evaluated = false;
        bad.sendGain = {0.9f, 0.9f, 0.9f, 0.9f};
        audio::FmodMasterEfxBridge::tick(sys, true, true, 0.7f);
        audio::FmodMasterEfxBridge::publishAcoustics(bad);
        leak += mixer.runBurst(0.7f, 2) + mixer.runSilence(8);

        bad.evaluated = true;
        bad.sendGain[1] = std::numeric_limits<float>::quiet_NaN();
        audio::FmodMasterEfxBridge::publishAcoustics(bad);
        leak += mixer.runBurst(0.7f, 2) + mixer.runSilence(8);

        bad.sendGain = {-0.2f, 0.5f, 0.5f, 0.5f};
        audio::FmodMasterEfxBridge::publishAcoustics(bad);
        leak += mixer.runBurst(0.7f, 2) + mixer.runSilence(8);
        expect(leak == 0.0 && !audio::FmodMasterEfxBridge::status().inputPermitted,
               "unevaluated, NaN, and negative acoustics are strictly rejected");

        // 2. Open field via RoomAcousticController stays strictly silent.
        SceneWorld world;
        spr::RoomAcousticController ctrl;
        world.kind = SceneWorld::Kind::OpenField;
        applySnapshot(sys, ctrl.evaluateNow(world, {0.5, 2.62, 0.5}));
        expect(mixer.runBurst(0.7f, 2) + mixer.runSilence(10) == 0.0 &&
                   !audio::FmodMasterEfxBridge::status().inputPermitted,
               "open field via RoomAcousticController produces zero wet signal");

        // 3. Open cliff (echo-only, open sky) produces discrete delayed OpenAL Echo.
        ctrl.reset();
        world.kind = SceneWorld::Kind::Cliff;
        const auto cliffSnap = ctrl.evaluateNow(world, {0.5, 2.62, 0.5});
        expect(!cliffSnap.reverbAuthorized && cliffSnap.echoAuthorized,
               "open cliff grants echo-only permission");
        applySnapshot(sys, cliffSnap, true, true);
        mixer.runSilence(8); // ramp smoothers
        mixer.runBurst(0.80f, 1);
        const double preEcho = mixer.runSilence(6);   // ~0..64 ms (before 150 ms cliff return)
        const double echoWindow = mixer.runSilence(30); // ~64..384 ms (cliff echo arrives)
        const auto cliffSt = audio::FmodMasterEfxBridge::status();
        std::printf("[gate-int] open cliff: preEcho=%g echoWindow=%g revSend=%g echoSend=%g\n",
                    preEcho, echoWindow, cliffSt.lastReverbSend, cliffSt.lastEchoSend);
        expect(cliffSt.inputPermitted && cliffSt.lastReverbSend == 0.0f &&
                   cliffSt.lastEchoSend > 0.05f && echoWindow > 1.0e-4 &&
                   echoWindow > preEcho * 5.0,
               "open cliff renders discrete delayed echo without reverb wash");

        // 4. Independent feature toggles (reverb-only, echo-only, both-off).
        ctrl.reset();
        world.kind = SceneWorld::Kind::LargeStoneCavern;
        const auto cavernSnap = ctrl.evaluateNow(world, {0.5, 2.62, 0.5});
        applySnapshot(sys, cavernSnap, true, false); // reverb only
        mixer.runSilence(8);
        auto st = audio::FmodMasterEfxBridge::status();
        expect(st.inputPermitted && st.lastReverbSend > 0.1f && st.lastEchoSend == 0.0f,
               "echo=false silences echo send while keeping reverb active");

        applySnapshot(sys, cavernSnap, false, true); // echo only, even with wet=0
        audio::FmodMasterEfxBridge::tick(sys, false, true, 0.0f);
        mixer.runSilence(8);
        st = audio::FmodMasterEfxBridge::status();
        expect(st.inputPermitted && st.lastReverbSend == 0.0f && st.lastEchoSend > 0.05f,
               "reverb=false silences reverb send while echo-only remains audible");

        audio::FmodMasterEfxBridge::tick(sys, false, false, 0.6f); // both off
        mixer.runSilence(4);
        st = audio::FmodMasterEfxBridge::status();
        const double bothOffResidual = mixer.runBurst(0.75f, 2) + mixer.runSilence(4);
        expect(!st.inputPermitted && st.outputPermission == 0.0f && bothOffResidual == 0.0,
               "disabling both reverb and echo silences wet output immediately");

        // 5. Small wood room vs large stone cavern rendered late-tail scaling.
        auto measureSceneLateTail = [&](SceneWorld::Kind kind) -> double {
            audio::FmodMasterEfxBridge::stop();
            attachDefaultSilent(sys);
            spr::RoomAcousticController localCtrl;
            SceneWorld localWorld;
            localWorld.kind = kind;
            const auto snap = localCtrl.evaluateNow(localWorld, {0.5, 2.62, 0.5});
            applySnapshot(sys, snap, true, false);
            mixer.runSilence(8);
            mixer.runBurst(0.80f, 3);
            mixer.runSilence(45); // skip first ~0.48 s
            return mixer.runSilence(50); // measure ~0.48..1.01 s
        };
        const double woodLate = measureSceneLateTail(SceneWorld::Kind::SmallWoodRoom);
        const double cavernLate = measureSceneLateTail(SceneWorld::Kind::LargeStoneCavern);
        std::printf("[gate-int] rendered late tail: smallWoodRoom=%g largeStoneCavern=%g\n",
                    woodLate, cavernLate);
        expect(cavernLate > 1.0e-4 && cavernLate > woodLate * 5.0,
               "large stone cavern renders substantially longer OpenAL tail than small wood room");

        // 6. Clean stop() + fresh restart inherits ZERO permission or stale tail.
        audio::FmodMasterEfxBridge::stop();
        attachDefaultSilent(sys);
        const auto fresh = audio::FmodMasterEfxBridge::status();
        const double restartLeak = mixer.runBurst(0.75f, 2) + mixer.runSilence(10);
        expect(!fresh.inputPermitted && fresh.outputPermission == 0.0f &&
                   fresh.acousticsAgeMs == -1 && restartLeak == 0.0,
               "fresh restart after stop() inherits zero permission and zero wet tail");

        audio::FmodMasterEfxBridge::stop();
    } else if (suite == "tail") {
        // Cave-exit tail preservation + outdoor input rejection + 3.0s window + 200ms fade
        // + stale measurement expiry.
        auto runExitScenario = [&](bool injectOutdoorBurst) -> double {
            attachDefaultSilent(sys);
            spr::AcousticResult cathedral{};
            cathedral.evaluated = true;
            cathedral.sendGain = {0.4f, 0.65f, 0.85f, 0.90f};
            cathedral.sendCutoff = {0.92f, 0.90f, 0.88f, 0.85f};
            audio::FmodMasterEfxBridge::publishRoomShape(10.0f, 0.85f, 0.92f);
            audio::FmodMasterEfxBridge::publishAcoustics(cathedral);
            audio::FmodMasterEfxBridge::tick(sys, true, false, 0.65f);
            mixer.runSilence(10);
            mixer.runBurst(0.85f, 4); // charge a strong 10 s cavern tail
            mixer.runSilence(6);

            // Exit cave into open field: input stops, existing tail rings on!
            spr::AcousticResult openField{};
            openField.evaluated = true;
            audio::FmodMasterEfxBridge::publishAcoustics(openField);
            audio::FmodMasterEfxBridge::tick(sys, true, false, 0.0f);
            mixer.runSilence(3);

            const auto exitSt = audio::FmodMasterEfxBridge::status();
            expect(!exitSt.inputPermitted && exitSt.tailActive &&
                       exitSt.outputPermission > 0.95f && exitSt.lastReverbSend == 0.0f,
                   "cave exit stops input immediately while preserving active tail output");

            const double earlyTail = mixer.runSilence(15);
            expect(earlyTail > 1.0e-4, "existing cave tail stays audible after exit");

            // Optionally play a loud outdoor sound mid-tail: must add ZERO new reverb!
            if (injectOutdoorBurst) {
                mixer.runBurst(0.90f, 3);
            } else {
                mixer.runSilence(3);
            }
            const double postOutdoorTail = mixer.runSilence(20);
            audio::FmodMasterEfxBridge::stop();
            return postOutdoorTail;
        };

        const double tailQuietOutdoor = runExitScenario(false);
        const double tailLoudOutdoor = runExitScenario(true);
        std::printf("[gate-int] post-exit tail: quietOutdoor=%g loudOutdoor=%g\n",
                    tailQuietOutdoor, tailLoudOutdoor);
        expect(tailQuietOutdoor > 1.0e-5 &&
                   std::abs(tailLoudOutdoor - tailQuietOutdoor) <= tailQuietOutdoor * 0.15,
               "loud outdoor sound after cave exit injects ZERO new reverb into tail");

        // Verify bounded 3.0 s tail window followed by 200 ms fade to exact 0.0, AND
        // verify automatic 2.0 s freshness expiry without calling clearAcoustics()!
        attachDefaultSilent(sys);
        spr::AcousticResult cave{};
        cave.evaluated = true;
        cave.sendGain = {0.35f, 0.6f, 0.85f, 0.90f};
        cave.sendCutoff = {0.9f, 0.9f, 0.9f, 0.9f};
        audio::FmodMasterEfxBridge::publishRoomShape(14.0f, 0.9f, 0.92f);
        audio::FmodMasterEfxBridge::publishAcoustics(cave);
        audio::FmodMasterEfxBridge::tick(sys, true, false, 0.65f);
        mixer.runSilence(8);
        mixer.runBurst(0.85f, 4);
        mixer.runSilence(4);
        expect(audio::FmodMasterEfxBridge::status().inputPermitted, "cave input permitted");

        // Wait past 2.0 s freshness window without publishing: permission must auto-expire!
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        const double duringTail = mixer.runSilence(6);
        const auto staleSt = audio::FmodMasterEfxBridge::status();
        expect(!staleSt.inputPermitted && staleSt.tailActive && duringTail > 1.0e-5,
               "stale measurement (>=2s) stops new input while bounded tail remains audible");

        // Advance past the remaining 3.0 s tail window from lastAllowed, then step
        // through the 200 ms linear fade and verify intermediate ramp + exact 0.0 end.
        std::this_thread::sleep_for(std::chrono::milliseconds(1050));
        bool sawMidFade = false;
        for (int b = 0; b < 32; ++b) {
            mixer.runSilence(1);
            const float op = audio::FmodMasterEfxBridge::status().outputPermission;
            if (op > 0.05f && op < 0.95f) sawMidFade = true;
        }
        const auto fadedSt = audio::FmodMasterEfxBridge::status();
        const double afterFadeResidual = mixer.runBurst(0.80f, 2) + mixer.runSilence(8);
        std::printf("[gate-int] post-fade: sawMidFade=%d outPerm=%g residual=%g\n",
                    sawMidFade ? 1 : 0, fadedSt.outputPermission, afterFadeResidual);
        expect(sawMidFade, "output permission ramps smoothly through 200ms fade");
        expect(!fadedSt.inputPermitted && !fadedSt.tailActive &&
                   fadedSt.outputPermission == 0.0f && afterFadeResidual == 0.0,
               "wet return reaches exact 0.0 after bounded tail + 200ms fade");

        audio::FmodMasterEfxBridge::stop();
    }

    dlclose(library);
    if (g_failures == 0)
        std::printf("[gate-int] suite '%s' PASS\n", suite.c_str());
    return g_failures == 0 ? 0 : 1;
}
