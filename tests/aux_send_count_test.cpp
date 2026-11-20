// Verifies OpenAL Soft EFX auxiliary send count, tail-preserving per-send mute,
// band-3 cavern routing, and real auxiliary-slot commit of room decay & echo params.

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

#include "audio/OpenAlSoftEfx.hpp"
#include "spr/SoundPhysicsConfig.hpp"

int main() {
    sprbedrock::audio::OpenAlSoftEfx efx;
    if (!efx.initializeLoopback(48000)) {
        std::fprintf(stderr, "[sends] OpenAL Soft loopback could not open\n");
        return 1;
    }

    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "[sends] FAILED: %s\n", what);
            ++failures;
        }
    };

    const int sends = efx.maxAuxiliarySends();
    std::printf("[sends] context auxiliary sends = %d (want >= 4)\n", sends);
    expect(sends >= 4, "loopback context requests and provides >= 4 auxiliary sends");

    ALCcontext* previous = efx.makeCurrent();
    expect(alcGetCurrentContext() == efx.context(), "loopback context is current");

    sprbedrock::spr::SoundPhysicsConfig config;
    expect(efx.configureReverbBands(config), "four SPR reverb bands configure and attach");

    const auto& reverbs = efx.reverbs();
    const auto& sendFilters = efx.sendFilters();
    for (std::size_t i = 0; i < reverbs.size(); ++i)
        expect(reverbs[i] != 0, "reverb effect allocated");

    ALuint source = 0;
    alGenSources(1, &source);
    expect(source != 0, "probe source created");
    expect(efx.wireLoopbackSource(source, 0.0f, 0.0f), "wire loopback source at zero gain");

    // 1. applySilentSends zeroes every per-send filter + echo filter while leaving EFX
    // reverb effect gains > 0 so already-accumulated room tails are never truncated.
    expect(efx.applySilentSends(source), "applySilentSends succeeds");
    for (std::size_t i = 0; i < sendFilters.size(); ++i) {
        float sendGain = 1.0f;
        alGetFilterf(sendFilters[i], AL_LOWPASS_GAIN, &sendGain);
        expect(sendGain == 0.0f, "reverb send filter muted to exact 0.0");
    }
    {
        float echoGain = 1.0f;
        alGetFilterf(efx.echoFilter(), AL_LOWPASS_GAIN, &echoGain);
        expect(echoGain == 0.0f, "echo send filter muted to exact 0.0");
        float directGain = 0.0f, directHf = 0.0f;
        alGetFilterf(efx.directFilter(), AL_LOWPASS_GAIN, &directGain);
        alGetFilterf(efx.directFilter(), AL_LOWPASS_GAINHF, &directHf);
        expect(directGain == 1.0f && directHf == 1.0f, "direct filter restored to flat unity");
    }
    for (std::size_t i = 0; i < reverbs.size(); ++i) {
        float effGain = 0.0f;
        alGetEffectf(reverbs[i], AL_EAXREVERB_GAIN, &effGain);
        expect(effGain > 0.0f, "effect gain left intact so running tails are not clipped");
    }

    // 2. applyLoopbackAcoustics restores every send filter, including band-3 large-cavern
    // routing onto send 3 when sendGain[2] == 0 and sendGain[3] > 0.
    sprbedrock::spr::AcousticResult cavern{};
    cavern.evaluated = true;
    cavern.sendGain = {0.0f, 0.0f, 0.0f, 0.72f};
    cavern.sendCutoff = {1.0f, 1.0f, 1.0f, 0.82f};
    cavern.echoSendGain = 0.35f;
    cavern.echoDelay = 0.17f;
    cavern.echoLrDelay = 0.14f;
    cavern.echoDamping = 0.55f;
    cavern.echoFeedback = 0.48f;
    cavern.echoSpread = -0.5f;
    cavern.directGain = 0.0f;
    cavern.directCutoff = 0.0f;
    expect(efx.applyLoopbackAcoustics(source, cavern, 1.0f), "apply cavern acoustics");
    {
        float band2Gain = 0.0f, band3Gain = 0.0f, echoGain = 0.0f, committedDelay = 0.0f;
        alGetFilterf(sendFilters[2], AL_LOWPASS_GAIN, &band2Gain);
        alGetFilterf(sendFilters[3], AL_LOWPASS_GAIN, &band3Gain);
        alGetFilterf(efx.echoFilter(), AL_LOWPASS_GAIN, &echoGain);
        alGetEffectf(efx.echoEffect(), AL_ECHO_DELAY, &committedDelay);
        if (efx.maxAuxiliarySends() >= 5) {
            expect(std::abs(band2Gain - 0.0f) < 1.0e-3f,
                   "band 2 stays independent on send 3 when 5 sends are available");
            expect(std::abs(band3Gain - 0.72f) < 1.0e-3f,
                   "band 3 routes directly to dedicated cavern send 4");
        } else {
            expect(std::abs(band2Gain - 0.72f) < 1.0e-3f,
                   "band 3 routes to combined late reverb send 3 on 4-send fallback");
        }
        expect(std::abs(echoGain - 0.35f) < 1.0e-3f, "echo send gain applied");
        expect(std::abs(committedDelay - 0.17f) < 1.0e-3f, "echo delay written");
    }

    // 3. Slot-commit verification: applyReverbShape(0.25s) vs applyReverbShape(6.5s)
    // must keep SPR's ascending 4-band decay hierarchy AND change rendered late-tail
    // energy in ALC_SOFT_loopback by > 10x (regression guard for missing slot commit).
    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    expect(renderSamples != nullptr, "alcRenderSamplesSOFT available");

    auto measureLateTail = [&](float decaySec) -> double {
        efx.configureReverbBands(config);
        expect(efx.applyReverbShape(decaySec, 0.75f, 0.90f), "applyReverbShape commits");
        float prevDecay = 0.0f;
        for (std::size_t i = 0; i < reverbs.size(); ++i) {
            float d = 0.0f;
            alGetEffectf(reverbs[i], AL_EAXREVERB_DECAY_TIME, &d);
            expect(d >= prevDecay, "band decay increases monotonically from early to cavern");
            prevDecay = d;
        }
        ALuint src = 0, buf = 0, mute = 0;
        alGenSources(1, &src);
        alGenBuffers(1, &buf);
        alGenFilters(1, &mute);
        alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);

        std::vector<short> burst(480 * 2, 0);
        for (std::size_t i = 0; i < burst.size(); ++i)
            burst[i] = (i % 4 < 2) ? static_cast<short>(22000) : static_cast<short>(-22000);
        alBufferData(buf, AL_FORMAT_STEREO16, burst.data(),
                     static_cast<ALsizei>(burst.size() * sizeof(short)), 48000);
        alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));

        sprbedrock::spr::AcousticResult r{};
        r.evaluated = true;
        r.sendGain = {0.35f, 0.55f, 0.80f, 0.80f};
        r.sendCutoff = {0.9f, 0.9f, 0.9f, 0.9f};
        efx.applyLoopbackAcoustics(src, r, 1.0f);
        alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));
        alSourcePlay(src);

        std::vector<float> block(512 * 2, 0.0f);
        double lateEnergy = 0.0;
        // Render 1.4 seconds; measure energy after 0.65 s where short 0.25 s room has
        // died out while 6.5 s cavern slot is still ringing strongly.
        for (int b = 0; b < 132; ++b) {
            renderSamples(efx.device(), block.data(), 512);
            if (b >= 62) {
                for (float s : block) lateEnergy += static_cast<double>(s) * s;
            }
        }
        alSourceStop(src);
        alDeleteSources(1, &src);
        alDeleteBuffers(1, &buf);
        alDeleteFilters(1, &mute);
        // Drain leftover tail before next measurement.
        for (int b = 0; b < 400; ++b) renderSamples(efx.device(), block.data(), 512);
        return lateEnergy;
    };

    if (renderSamples != nullptr) {
        const double shortRoomLate = measureLateTail(0.22f);
        const double cavernLate = measureLateTail(6.50f);
        std::printf("[sends] slot-commit late tail: short(0.22s)=%g cavern(6.5s)=%g\n",
                    shortRoomLate, cavernLate);
        expect(cavernLate > 1.0e-3 && cavernLate > shortRoomLate * 20.0,
               "applyReverbShape updates live auxiliary effect slots (cavern >> short room)");
    }

    alDeleteSources(1, &source);
    efx.restoreCurrent(previous);
    efx.shutdown();
    return failures == 0 ? 0 : 1;
}
