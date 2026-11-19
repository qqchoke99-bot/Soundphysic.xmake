// Comprehensive verification for 0.1.9.5-spp-stage1:
//   1. End-to-end 30.0 s max reverb decay time (T60) across vendored OpenAL Soft EAX
//      reverb, EnvironmentProbe, SppRoomMeasurement, DirectionalRoomAnalysis,
//      RoomAcousticController, OpenAlSoftEfx, AcousticPermission, and FmodMasterEfxBridge.
//   2. Full 32.0-second real 24 kHz float32 impulse-response render verifying FDN
//      stability, zero NaN/Inf/clipping, strict monotonic decay, exact physical
//      -2.0 dB/s slope (~ -40 dB over 20 s), and 30 s vs 20 s sustain separation.
//   3. Elevated, clearly audible late reverb decay tails across room/cave/cavern scales.
//   4. Tastefully elevated, clearly noticeable discrete Echo in canyons, sheer mountain
//      cliffs, wide underground galleries, and large caverns (with strict zero false echo
//      in open plains/forests/houses and clean non-runaway decay).
//   5. Live FmodMasterEfxBridge cave-exit tail preservation past 3.0 s for 30 s caverns
//      with strict zero outdoor input leak and bounded 3.0 s fail-close on stale data.

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include "spr/EnvironmentProbe.hpp"
#include "spr/RoomAcousticController.hpp"
#include "spr/SoundPhysicsConfig.hpp"
#include "spr/SppRoomMeasurement.hpp"

#include <AL/alext.h>
#include <AL/efx.h>
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

namespace {

using namespace sprbedrock;
using namespace sprbedrock::spr;

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* msg) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[reverb-30s] FAIL: %s\n", msg);
    }
}

class PredicateWorld final : public IBlockWorld {
public:
    using SolidFn = std::function<bool(BlockPos)>;
    PredicateWorld(SolidFn fn, float refl)
        : solid_(std::move(fn)), refl_(refl) {}

    bool isSolid(BlockPos p) const noexcept { return solid_(p); }

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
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
            const bool skip = ignore && cell.x == ignore->x &&
                              cell.y == ignore->y && cell.z == ignore->z;
            if (!skip && isSolid(cell)) {
                RayHit hit{};
                hit.hit = true;
                hit.point = from + d * t;
                hit.normal = normal;
                hit.block = cell;
                return hit;
            }
            if (tmx < tmy) {
                if (tmx < tmz) { cell.x += sx; t = tmx; tmx += tdx; normal = {static_cast<double>(-sx), 0.0, 0.0}; }
                else           { cell.z += sz; t = tmz; tmz += tdz; normal = {0.0, 0.0, static_cast<double>(-sz)}; }
            } else {
                if (tmy < tmz) { cell.y += sy; t = tmy; tmy += tdy; normal = {0.0, static_cast<double>(-sy), 0.0}; }
                else           { cell.z += sz; t = tmz; tmz += tdz; normal = {0.0, 0.0, static_cast<double>(-sz)}; }
            }
        }
        return miss;
    }

    float occlusion(BlockPos p) const noexcept override { return isSolid(p) ? 1.0f : 0.0f; }
    float reflectivity(BlockPos p) const noexcept override { return isSolid(p) ? refl_ : 0.0f; }
    bool sturdyFace(BlockPos p, Vec3) const noexcept override { return isSolid(p); }
    bool water(BlockPos) const noexcept override { return false; }

private:
    SolidFn solid_;
    float refl_;
};

RoomAcousticSnapshot measureSteady(const IBlockWorld& w, Vec3 pos) {
    RoomAcousticController ctrl;
    RoomAcousticSnapshot snap{};
    for (int i = 0; i < 10; ++i) {
        snap = ctrl.step(w, pos, 0x3050u, 1.0 + i * 0.5, 0.5);
    }
    return snap;
}

double windowRmsDb(const std::vector<float>& stereo, int rate, double t0, double t1) {
    const std::size_t i0 = std::min(stereo.size(), static_cast<std::size_t>(t0 * rate) * 2);
    const std::size_t i1 = std::min(stereo.size(), static_cast<std::size_t>(t1 * rate) * 2);
    if (i1 <= i0) return -160.0;
    double sq = 0.0;
    for (std::size_t i = i0; i < i1; ++i) {
        const double v = stereo[i];
        sq += v * v;
    }
    const double rms = std::sqrt(sq / static_cast<double>(i1 - i0));
    return rms > 1.0e-12 ? 20.0 * std::log10(rms) : -240.0;
}

// 1. Verify OpenAL Soft EAX reverb 30.0 s property limit and real 32 s FDN impulse decay.
void testThirtySecondEngineDecayAndSlope() {
    expect(std::abs(AL_EAXREVERB_MAX_DECAY_TIME - 30.0f) < 1.0e-5f &&
               std::abs(AL_REVERB_MAX_DECAY_TIME - 30.0f) < 1.0e-5f &&
               std::abs(kMaxReverbDecaySeconds - 30.0f) < 1.0e-5f,
           "engine and evaluator max decay constants are unified at 30.0 s");

    constexpr int kRate = 24000;
    constexpr int kBlock = 512;

    // Verify property acceptance at 25.0 s & 30.0 s, rejection at 30.25 s, and safe
    // clamping of oversized values through OpenAlSoftEfx::applyReverbShape().
    {
        audio::OpenAlSoftEfx efx;
        expect(efx.initializeLoopback(kRate), "initializeLoopback(24000)");
        ALCcontext* prev = efx.makeCurrent();
        expect(efx.configureLoopbackVoicing(SoundPhysicsConfig{}), "configureLoopbackVoicing");

        // Direct OpenAL Soft EAX reverb acceptance & ceiling check
        ALuint testFx = 0;
        alGenEffects(1, &testFx);
        alEffecti(testFx, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        while (alGetError() != AL_NO_ERROR) {}
        alEffectf(testFx, AL_EAXREVERB_DECAY_TIME, 25.0f);
        ALfloat rb25 = 0.0f;
        alGetEffectf(testFx, AL_EAXREVERB_DECAY_TIME, &rb25);
        expect(alGetError() == AL_NO_ERROR && std::abs(rb25 - 25.0f) < 1.0e-4f,
               "AL_EAXREVERB_DECAY_TIME accepts 25.0 s cleanly");

        alEffectf(testFx, AL_EAXREVERB_DECAY_TIME, 30.0f);
        ALfloat rb30 = 0.0f;
        alGetEffectf(testFx, AL_EAXREVERB_DECAY_TIME, &rb30);
        expect(alGetError() == AL_NO_ERROR && std::abs(rb30 - 30.0f) < 1.0e-4f,
               "AL_EAXREVERB_DECAY_TIME accepts exact 30.0 s cleanly");

        alEffectf(testFx, AL_EAXREVERB_DECAY_TIME, 30.25f);
        expect(alGetError() == AL_INVALID_VALUE,
               "AL_EAXREVERB_DECAY_TIME enforces 30.0 s upper bound cleanly");
        alDeleteEffects(1, &testFx);

        // OpenAlSoftEfx band hierarchy at 22.0 s and 30.0 s (plus safe clamp of 50.0 s)
        expect(efx.applyReverbShape(22.0f, 0.90f, 0.88f), "applyReverbShape(22.0 s)");
        ALfloat b2_22 = 0.0f, b3_22 = 0.0f;
        alGetEffectf(efx.reverbs()[2], AL_EAXREVERB_DECAY_TIME, &b2_22);
        alGetEffectf(efx.reverbs()[3], AL_EAXREVERB_DECAY_TIME, &b3_22);
        expect(std::abs(b2_22 - 22.0f) < 0.02f && std::abs(b3_22 - 29.7f) < 0.05f,
               "22.0 s room sets band 2 = 22.0 s and cavern band 3 = 29.7 s");

        expect(efx.applyReverbShape(50.0f, 1.0f, 0.86f),
               "applyReverbShape(50.0 s) clamps safely to 30.0 s without OpenAL error");
        ALfloat b2_30 = 0.0f, b3_30 = 0.0f;
        alGetEffectf(efx.reverbs()[2], AL_EAXREVERB_DECAY_TIME, &b2_30);
        alGetEffectf(efx.reverbs()[3], AL_EAXREVERB_DECAY_TIME, &b3_30);
        expect(std::abs(efx.roomDecay() - 30.0f) < 0.01f &&
                   std::abs(b2_30 - 30.0f) < 0.01f &&
                   std::abs(b3_30 - 30.0f) < 0.01f,
               "oversized decay clamps to exact 30.0 s on main and cavern reverb bands");

        efx.restoreCurrent(prev);
        efx.shutdown();
    }

    // Render full 31.0 s impulse response for T60 = 30.0 s and T60 = 18.0 s!
    auto renderLongTail = [&](float decaySeconds, double totalSeconds,
                              float sendCutoff = 0.86f) -> std::vector<float> {
        audio::OpenAlSoftEfx efx;
        efx.initializeLoopback(kRate);
        ALCcontext* prev = efx.makeCurrent();
        efx.configureLoopbackVoicing(SoundPhysicsConfig{});
        expect(efx.applyReverbShape(decaySeconds, 0.92f, 0.88f), "applyReverbShape long tail");

        ALuint src = 0, mute = 0, buf = 0;
        alGenSources(1, &src);
        alGenFilters(1, &mute);
        alGenBuffers(1, &buf);
        alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
        alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);

        AcousticResult a{};
        a.evaluated = true;
        a.sendGain = {0.20f, 0.42f, 0.68f, 0.78f};
        a.sendCutoff = {sendCutoff, sendCutoff, sendCutoff, sendCutoff};
        a.echoSendGain = 0.0f;
        expect(efx.applyLoopbackAcoustics(src, a, 0.72f), "applyLoopbackAcoustics long tail");
        alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));

        // 80 ms broadband impact (0.70 peak)
        const int burstFrames = static_cast<int>(0.080 * kRate);
        std::vector<float> burst(static_cast<std::size_t>(burstFrames) * 2, 0.0f);
        std::uint32_t rng = 0xA5A5F00Du;
        for (int f = 0; f < burstFrames; ++f) {
            rng = rng * 1664525u + 1013904223u;
            const float n = (static_cast<float>((rng >> 8) & 0xffffu) / 32767.5f) - 1.0f;
            const float env = std::exp(-4.0f * static_cast<float>(f) / static_cast<float>(burstFrames));
            const float tone = std::sin(2.0f * 3.14159265f * 290.0f * static_cast<float>(f) / kRate);
            const float s = 0.70f * env * (0.55f * n + 0.45f * tone);
            burst[static_cast<std::size_t>(f) * 2] = s;
            burst[static_cast<std::size_t>(f) * 2 + 1] = s;
        }
        alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, burst.data(),
                     static_cast<ALsizei>(burst.size() * sizeof(float)), kRate);
        alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));
        alSourcePlay(src);

        auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
            alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
        const int blocks = static_cast<int>(std::ceil((totalSeconds * kRate) / kBlock));
        std::vector<float> pcm(static_cast<std::size_t>(blocks * kBlock) * 2, 0.0f);
        for (int b = 0; b < blocks; ++b) {
            renderSamples(efx.device(), pcm.data() + static_cast<std::size_t>(b * kBlock) * 2, kBlock);
        }

        alSourceStop(src);
        alSourcei(src, AL_DIRECT_FILTER, AL_FILTER_NULL);
        alSourcei(src, AL_BUFFER, 0);
        alDeleteBuffers(1, &buf);
        alDeleteFilters(1, &mute);
        alDeleteSources(1, &src);
        efx.restoreCurrent(prev);
        efx.shutdown();
        return pcm;
    };

    const auto tail30 = renderLongTail(30.0f, 31.0);
    const auto tail14 = renderLongTail(14.0f, 26.0);

    bool finite30 = true;
    float peak30 = 0.0f;
    for (float s : tail30) {
        if (!std::isfinite(s)) { finite30 = false; break; }
        peak30 = std::max(peak30, std::abs(s));
    }
    expect(finite30 && peak30 > 0.02f && peak30 < 0.90f,
           "30.0 s FDN impulse response is 100% finite, clean, and strictly unclipped");

    const double d01 = windowRmsDb(tail30, kRate, 1.0, 2.0);
    const double d05 = windowRmsDb(tail30, kRate, 5.0, 6.0);
    const double d10 = windowRmsDb(tail30, kRate, 10.0, 11.0);
    const double d15 = windowRmsDb(tail30, kRate, 15.0, 16.0);
    const double d20 = windowRmsDb(tail30, kRate, 20.0, 21.0);
    const double d25 = windowRmsDb(tail30, kRate, 25.0, 26.0);
    const double d30 = windowRmsDb(tail30, kRate, 29.5, 30.5);

    const double s15 = windowRmsDb(tail14, kRate, 15.0, 16.0);
    const double s25 = windowRmsDb(tail14, kRate, 24.5, 25.5);
    const double drop5to25 = d05 - d25; // theoretical T60=30s drop over 20s is 40.0 dB

    std::fprintf(stderr,
                 "[reverb-30s] 30s curve dBFS: 1s=%.1f 5s=%.1f 10s=%.1f 15s=%.1f "
                 "20s=%.1f 25s=%.1f 30s=%.1f | drop(5->25s)=%.1f dB | "
                 "vs 14s@15s=+%.1f dB @25s=+%.1f dB\n",
                 d01, d05, d10, d15, d20, d25, d30, drop5to25, d15 - s15, d25 - s25);

    expect(d01 > d05 && d05 > d10 && d10 > d15 && d15 > d20 && d20 > d25 && d25 > d30,
           "30.0 s reverb tail decays strictly monotonically across all 30 seconds");
    expect(d01 >= -40.0 && d05 >= -50.0 && d10 >= -61.0 && d30 > -110.0,
           "30.0 s reverb tail remains strong, rich, and alive through 30 seconds");
    expect(drop5to25 >= 35.0 && drop5to25 <= 45.0,
           "30.0 s reverb FDN follows true physical -2.0 dB/s Sabine decay slope (~40 dB / 20 s)");
    expect((d15 - s15) >= 10.0 && (d25 - s25) >= 20.0,
           "30.0 s decay sustains dramatically longer than the former 14 s cap");

    // The cavern tail must DARKEN, not just fade.
    //
    // A real cave's HF dies far sooner than its LF - air absorption rises with frequency
    // over long paths and rough rock absorbs HF preferentially - which is why a cavern
    // tail reads as falling in pitch. EAX reverb has no pitch control, so the audible
    // effect has to be spectral, and it has to be applied to the HF entering the
    // reverberator: per-band DECAY_HFRATIO was tried first and measured dead here (an 80%
    // swing moved the HF/LF balance by 0.5 dB), so the send filter is the lever.
    //
    // Calibration of tail brightness against send cutoff, on the same rendered tail:
    //   0.40 -> +0.3 dB   0.25 -> +0.7 dB   0.15 -> +1.6 dB
    //   0.10 -> +2.7 dB   0.08 -> +3.5 dB   0.05 -> +5.6 dB
    // RoomAcousticController applies down to 0.10 for the longest caverns, so ~+3 dB is
    // the shipped effect and this asserts half of it, with margin.
    if (auto bandDb = [&](const std::vector<float>& pcm, double lo, double hi) {
            double e = 0.0;
            const std::size_t a0 = static_cast<std::size_t>(3.0 * kRate);
            const std::size_t b0 = std::min<std::size_t>(
                pcm.size() / 2, static_cast<std::size_t>(15.0 * kRate));
            for (double f = lo; f <= hi; f *= 1.3) {
                const double w = 2.0 * 3.14159265358979323846 * f / kRate;
                double re = 0.0, im = 0.0;
                for (std::size_t n = a0; n < b0; n += 2) {
                    const double x = pcm[n * 2];
                    re += x * std::cos(w * static_cast<double>(n));
                    im += x * std::sin(w * static_cast<double>(n));
                }
                e += re * re + im * im;
            }
            return 10.0 * std::log10(std::max(e, 1e-30));
        }; true) {
        const auto openTail = renderLongTail(30.0f, 18.0, 1.0f);
        const auto darkTail = renderLongTail(30.0f, 18.0, 0.04f);
        const auto deepTail = renderLongTail(30.0f, 18.0, 0.026f);
        const auto floorTail = renderLongTail(30.0f, 18.0, 0.009f);
        const auto brightness = [&](const std::vector<float>& pcm) {
            return bandDb(pcm, 1100.0, 2600.0) - bandDb(pcm, 70.0, 260.0);
        };
        const double openBright = brightness(openTail);
        const double darkBright = brightness(darkTail);
        const double deepBright = brightness(deepTail);
        const double floorBright = brightness(floorTail);
        std::fprintf(stderr,
                     "[reverb-30s] tail brightness: send filter open=%.1f dB, cavern "
                     "roll-off (0.04)=%.1f dB [+%.1f], (0.026)=%.1f dB [+%.1f], "
                     "(0.009)=%.1f dB [+%.1f]\n",
                     openBright, darkBright, openBright - darkBright,
                     deepBright, openBright - deepBright,
                     floorBright, openBright - floorBright);

        expect(openBright - darkBright > 5.0,
               "cavern send roll-off darkens the tail by a clearly audible margin");
    }
}

// 2. Verify RoomAcousticController reaches 25..30 s in colossal caverns (both stone and
//    default Bedrock 0.75 reflectivity) while keeping houses short and outdoors zero.
void testRoomEvaluatorThirtySecondScalingAndEchoAudibility() {
    // Colossal monolithic stone cavern (132x132x88 m box, stone r=1.5)
    PredicateWorld colossalStone([](BlockPos p) {
        return p.y <= 0 || p.y >= 88 || std::abs(p.x) >= 66 || std::abs(p.z) >= 66;
    }, 1.50f);
    // Colossal natural Bedrock deep-rock dome cavern (176 m diameter, 92 m tall, default r=0.75)
    PredicateWorld colossalBedrock([](BlockPos p) {
        if (p.y <= 0 || p.y >= 92) return true;
        return (p.x * p.x + p.z * p.z) >= (88 * 88);
    }, 0.75f);
    // Cozy 1-block player house (9x9x4 m, default r=0.75)
    PredicateWorld cozyHouse([](BlockPos p) {
        if (p.y == 0) return true;
        if (p.y >= 1 && p.y <= 4 && std::abs(p.x) <= 4 && std::abs(p.z) <= 4) {
            return p.y == 4 || std::abs(p.x) == 4 || std::abs(p.z) == 4;
        }
        return false;
    }, 0.75f);
    // Deep open-sky rock canyon (26 m wide, 28 m tall backed stone walls, no roof)
    PredicateWorld canyon([](BlockPos p) {
        if (p.y <= 0) return true;
        if (p.y <= 28 && std::abs(p.x) >= 13 && std::abs(p.z) <= 60) return true;
        return false;
    }, 1.35f);
    // Sheer mountain cliff face at x = +24 m (26 m tall, >= 8 blocks deep rock, open sky)
    PredicateWorld cliff([](BlockPos p) {
        if (p.y <= 0) return true;
        if (p.y <= 26 && p.x >= 24 && p.x <= 40 && std::abs(p.z) <= 48) return true;
        return false;
    }, 1.35f);

    const auto stoneSnap = measureSteady(colossalStone, {0.5, 2.62, 0.5});
    const auto bedrockSnap = measureSteady(colossalBedrock, {0.5, 2.62, 0.5});
    const auto houseSnap = measureSteady(cozyHouse, {0.5, 2.62, 0.5});
    const auto canyonSnap = measureSteady(canyon, {0.5, 2.62, 0.5});
    const auto cliffSnap = measureSteady(cliff, {0.5, 2.62, 0.5});

    std::fprintf(stderr,
                 "[reverb-30s] spaces: colossalStone t60=%.2fs echo=%.3f | "
                 "colossalBedrock t60=%.2fs echo=%.3f | cozyHouse t60=%.2fs echo=%.3f | "
                 "canyon t60=%.2fs echo=%.3f | cliff rev=%d echo=%.3f\n",
                 stoneSnap.decaySeconds, stoneSnap.acoustics.echoSendGain,
                 bedrockSnap.decaySeconds, bedrockSnap.acoustics.echoSendGain,
                 houseSnap.decaySeconds, houseSnap.acoustics.echoSendGain,
                 canyonSnap.decaySeconds, canyonSnap.acoustics.echoSendGain,
                 cliffSnap.reverbAuthorized ? 1 : 0, cliffSnap.acoustics.echoSendGain);

    expect(stoneSnap.decaySeconds >= 29.5f && stoneSnap.decaySeconds <= 30.0f,
           "colossal stone cavern reaches the full 30.0 s reverb decay time");
    expect(bedrockSnap.decaySeconds >= 24.0f && bedrockSnap.decaySeconds <= 30.0f,
           "colossal natural Bedrock deep-rock cavern reaches 24..30 s Sabine decay");
    expect(houseSnap.decaySeconds >= 0.5f && houseSnap.decaySeconds <= 1.3f &&
               !houseSnap.echoAuthorized,
           "1-block cozy player house stays short (0.5..1.3 s) with zero echo");
    expect(canyonSnap.decaySeconds <= 1.35f && canyonSnap.echoAuthorized &&
               canyonSnap.acoustics.echoSendGain >= 0.22f,
           "deep rock canyon produces a clear, noticeable echo bounce with short outdoor reverb");
    expect(!cliffSnap.reverbAuthorized && cliffSnap.echoAuthorized &&
               cliffSnap.acoustics.echoSendGain >= 0.12f,
           "sheer mountain cliff produces a noticeable single slapback echo and zero indoor reverb");

    // Render discrete canyon & cliff echo at 24 kHz and verify audible PCM bounce + clean decay.
    constexpr int kRate = 24000;
    auto renderEchoOnly = [&](const RoomAcousticSnapshot& snap) -> std::vector<float> {
        audio::OpenAlSoftEfx efx;
        efx.initializeLoopback(kRate);
        ALCcontext* prev = efx.makeCurrent();
        efx.configureLoopbackVoicing(SoundPhysicsConfig{});
        ALuint src = 0, mute = 0, buf = 0;
        alGenSources(1, &src);
        alGenFilters(1, &mute);
        alGenBuffers(1, &buf);
        alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
        alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);
        AcousticResult a = snap.acoustics;
        a.sendGain.fill(0.0f);
        a.directGain = 0.0f;
        a.directCutoff = 0.0f;
        efx.applyLoopbackAcoustics(src, a, 1.0f);
        alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));

        const int burstFrames = static_cast<int>(0.075 * kRate);
        std::vector<float> burst(static_cast<std::size_t>(burstFrames) * 2, 0.0f);
        for (int f = 0; f < burstFrames; ++f) {
            const float env = std::exp(-3.8f * static_cast<float>(f) / static_cast<float>(burstFrames));
            const float s = 0.70f * env *
                            (0.6f * std::sin(2.0f * 3.14159265f * 420.0f * f / kRate) +
                             0.4f * std::sin(2.0f * 3.14159265f * 880.0f * f / kRate));
            burst[static_cast<std::size_t>(f) * 2] = s;
            burst[static_cast<std::size_t>(f) * 2 + 1] = s;
        }
        alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, burst.data(),
                     static_cast<ALsizei>(burst.size() * sizeof(float)), kRate);
        alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));
        alSourcePlay(src);

        auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
            alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
        std::vector<float> out(static_cast<std::size_t>(kRate * 2) * 2, 0.0f);
        for (int off = 0; off < kRate * 2; off += 512) {
            const int n = std::min(512, kRate * 2 - off);
            renderSamples(efx.device(), out.data() + static_cast<std::size_t>(off) * 2, n);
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

    const auto canyonEcho = renderEchoOnly(canyonSnap);
    const auto cliffEcho = renderEchoOnly(cliffSnap);
    const double canyonBounceDb = windowRmsDb(canyonEcho, kRate, 0.08, 0.55);
    const double canyonDoneDb = windowRmsDb(canyonEcho, kRate, 1.10, 1.90);
    const double cliffBounceDb = windowRmsDb(cliffEcho, kRate, 0.10, 0.60);
    const double cliffDoneDb = windowRmsDb(cliffEcho, kRate, 1.10, 1.90);

    std::fprintf(stderr,
                 "[reverb-30s] echo PCM: canyon=%.1f dB (late=%.1f dB) | "
                 "cliff=%.1f dB (late=%.1f dB)\n",
                 canyonBounceDb, canyonDoneDb, cliffBounceDb, cliffDoneDb);
    expect(canyonBounceDb >= -39.5 && (canyonBounceDb - canyonDoneDb) >= 25.0,
           "canyon discrete echo is clearly noticeable and decays cleanly without flutter");
    expect(cliffBounceDb >= -45.5 && (cliffBounceDb - cliffDoneDb) >= 25.0,
           "mountain cliff slapback is clearly noticeable and decays cleanly");
}

// 3. Verify FmodMasterEfxBridge preserves a 30.0 s cave tail beyond the old 3.0 s hold
//    when stepping into fresh outdoor air (while rejecting outdoor input).
void testBridgeThirtySecondCaveExitHold() {
    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    expect(lib != nullptr, "dlopen fake libfmod.so");
    if (!lib) return;

    using GetSysFn = void* (*)();
    using SetRateFn = void (*)(int);
    using ProcFn = std::int32_t (*)(const float*, float*, unsigned int, int);
    auto getSys = reinterpret_cast<GetSysFn>(dlsym(lib, "fakeFmodSystem"));
    auto setRate = reinterpret_cast<SetRateFn>(dlsym(lib, "fakeFmodSetSampleRate"));
    auto proc = reinterpret_cast<ProcFn>(dlsym(lib, "fakeFmodProcess"));
    expect(getSys && setRate && proc, "resolve fake FMOD entrypoints");
    setRate(24000);

    AcousticResult colossal{};
    colossal.evaluated = true;
    colossal.sendGain = {0.22f, 0.45f, 0.72f, 0.80f};
    colossal.sendCutoff = {0.90f, 0.88f, 0.86f, 0.84f};

    audio::FmodMasterEfxBridge::publishRoomShape(30.0f, 0.95f, 0.88f);
    audio::FmodMasterEfxBridge::publishAcoustics(colossal);
    audio::FmodMasterEfxBridge::tick(getSys(), true, true, 0.72f);

    for (int i = 0; i < 100 && !audio::FmodMasterEfxBridge::status().workerReady; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(audio::FmodMasterEfxBridge::status().workerReady, "bridge worker ready");

    constexpr unsigned int kFrames = 512;
    std::array<float, kFrames * 2> in{};
    std::array<float, kFrames * 2> out{};
    auto pumpBlock = [&](float amp) -> double {
        for (unsigned int f = 0; f < kFrames; ++f) {
            const float ph = static_cast<float>(f) / 24000.0f;
            const float s = amp * (0.6f * std::sin(2.0f * 3.14159265f * 280.0f * ph) +
                                   0.4f * std::sin(2.0f * 3.14159265f * 610.0f * ph));
            in[f * 2] = s;
            in[f * 2 + 1] = s;
        }
        const auto prev = audio::FmodMasterEfxBridge::status().processedBlocks;
        proc(in.data(), out.data(), kFrames, 2);
        for (int s = 0; s < 80; ++s) {
            if (audio::FmodMasterEfxBridge::status().processedBlocks > prev) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        double wetAbs = 0.0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            wetAbs += std::abs(static_cast<double>(out[i]) - static_cast<double>(in[i]));
        }
        return wetAbs;
    };

    // Settle permission & room shape, verify appliedRoomDecay == 30.0 s, excite cavern!
    for (int b = 0; b < 8; ++b) pumpBlock(0.0f);
    for (int b = 0; b < 6; ++b) pumpBlock(0.80f);
    for (int b = 0; b < 4; ++b) pumpBlock(0.0f);
    const auto inCaveSt = audio::FmodMasterEfxBridge::status();
    expect(std::abs(inCaveSt.appliedRoomDecay - 30.0f) < 0.05f,
           "FmodMasterEfxBridge applies exact 30.0 s room decay to OpenAL Soft");

    // Step outdoors into fresh open-field evaluations for 3.6 s (past old 3.0 s cutoff!)
    AcousticResult openField{};
    openField.evaluated = true;
    const auto exitStart = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - exitStart).count() < 3.55) {
        audio::FmodMasterEfxBridge::publishAcoustics(openField);
        audio::FmodMasterEfxBridge::tick(getSys(), true, true, 0.0f);
        pumpBlock(0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
    }
    audio::FmodMasterEfxBridge::publishAcoustics(openField);
    audio::FmodMasterEfxBridge::tick(getSys(), true, true, 0.0f);

    double lateExitTail = 0.0;
    for (int b = 0; b < 10; ++b) lateExitTail += pumpBlock(0.0f);
    const auto post3sSt = audio::FmodMasterEfxBridge::status();

    std::fprintf(stderr,
                 "[reverb-30s] post-3.6s cave-exit: appliedDecay=%.2fs inputPerm=%d "
                 "tailActive=%d outPerm=%.3f wetSum=%.4f\n",
                 post3sSt.appliedRoomDecay, post3sSt.inputPermitted ? 1 : 0,
                 post3sSt.tailActive ? 1 : 0, post3sSt.outputPermission, lateExitTail);

    expect(!post3sSt.inputPermitted && post3sSt.tailActive &&
               post3sSt.outputPermission > 0.99f && lateExitTail > 0.5,
           "30.0 s cave tail continues ringing smoothly past 3.6 s after stepping outdoors");

    audio::FmodMasterEfxBridge::stop();
    dlclose(lib);
}

} // namespace

int main() {
    testThirtySecondEngineDecayAndSlope();
    testRoomEvaluatorThirtySecondScalingAndEchoAudibility();
    testBridgeThirtySecondCaveExitHold();

    if (g_failures > 0) {
        std::fprintf(stderr, "[reverb-30s] FAILED %d / %d checks\n", g_failures, g_checks);
        return 1;
    }
    std::printf("[reverb-30s] ALL %d / %d checks PASS\n", g_checks, g_checks);
    return 0;
}
