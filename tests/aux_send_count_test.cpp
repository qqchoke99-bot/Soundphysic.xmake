// Pins ALC_MAX_AUXILIARY_SENDS for the effect context.
//
// This is the bug behind "the reverb is more like multi echo, it has no reverb decay".
//
// ALC_MAX_AUXILIARY_SENDS is not inherited at a usable size - it has to be REQUESTED
// in the context attributes. On the vendored OpenAL Soft 1.25.2 the loopback device
// defaults to 2, and a context created without the attribute keeps 2:
//
//     device default                           = 2
//     context WITHOUT the attribute            = 2   <- what this code used to do
//     context WITH ALC_MAX_AUXILIARY_SENDS = 4 = 4
//
// The send layout is: 0 = reverb band 0, 1 = Echo, 2 = reverb band 1, 3 = reverb
// bands 2/3. With only two sends per source, bands 1/2/3 - the 0.55 s, 1.68 s and
// 4.14 s decays, i.e. every part of the reverb that produces a tail - were dropped.
// What survived was band 0 (0.15 s) plus Echo: a short diffuse burst followed by a
// discrete repeat. Exactly the reported sound.
//
// The Java original requests it explicitly (LibraryMixin):
//     buffer.put(EXTEfx.ALC_MAX_AUXILIARY_SENDS).put(4).put(0);

#include <cstdio>

#include <AL/al.h>
#include <AL/alext.h>

#include "audio/OpenAlSoftEfx.hpp"
#include "spr/AcousticEvaluator.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[sends] FAILED: %s\n", what);
        ++failures;
    }
}

}  // namespace

int main() {
    sprbedrock::audio::OpenAlSoftEfx efx;
    if (!efx.initializeLoopback(24000)) {
        std::fprintf(stderr, "[sends] loopback context unavailable; cannot test\n");
        return 1;
    }

    // The context must be current on THIS thread or every OpenAL call below silently
    // no-ops: applySilentSends returns false early and alGetEffectf leaves the value
    // untouched, which reads as "never muted" for the wrong reason.
    ALCcontext* previous = efx.makeCurrent();
    if (alcGetCurrentContext() != efx.context()) {
        std::fprintf(stderr, "[sends] could not make the EFX context current\n");
        return 1;
    }

    const int sends = efx.maxAuxiliarySends();
    std::printf("[sends] context auxiliary sends = %d (want >= 4)\n", sends);

    // Four is the full layout: three reverb bands plus the dedicated Echo slot.
    // Two is the failure mode this test exists for.
    expect(sends >= 4,
           "the context must expose at least 4 auxiliary sends, otherwise reverb bands "
           "1-3 have nowhere to go and the tail is lost");

    // The band wiring depends on the layout being complete. If this ever drops below 4
    // the reverb silently loses its decay again, so fail loudly instead.
    expect(static_cast<std::size_t>(sends) >= sprbedrock::audio::OpenAlSoftEfx::kAuxSends,
           "the requested send layout must actually be granted");

    // Every band must be wired to a slot, not just the first one. With two sends,
    // slots_[1] and slots_[2] had no source send pointing at them: they were live but
    // unreachable. With four they are reachable, which is what makes the "mute all
    // four paths" requirement in applySilentSends real rather than academic.
    const auto& slots = efx.slots();
    const auto& reverbs = efx.reverbs();
    for (std::size_t i = 0; i < slots.size(); ++i) {
        expect(slots[i] != 0, "every reverb band must have an auxiliary effect slot");
        expect(reverbs[i] != 0, "every reverb band must have an effect object");
    }

    // FAIL-CLOSED SYMMETRY. applySilentSends used to mute send 0 and the Echo send
    // only. Once four sends existed, bands 1-3 stayed audible with no measurement
    // published - the reverb played on every sound, including menu UI, and nothing
    // could turn it off because the room was never measured.
    //
    // After silencing, every band gain must be zero. Read back from OpenAL rather than
    // trusting the code path, so a band that is missed fails here.
    const ALuint source = [&] {
        ALuint s = 0;
        alGenSources(1, &s);
        return s;
    }();
    expect(source != 0, "probe source created");
    efx.applySilentSends(source);
    for (std::size_t i = 0; i < reverbs.size(); ++i) {
        float gain = 1.0f;
        alGetEffectf(reverbs[i], AL_EAXREVERB_GAIN, &gain);
        if (!(gain == 0.0f)) {
            std::fprintf(stderr, "[sends] FAILED: reverb band %zu still has gain %g after "
                                 "applySilentSends - it was not muted\n", i, gain);
            ++failures;
        }
    }

    // Then a measurement must bring every band back. Silencing must not be permanent.
    sprbedrock::spr::AcousticResult room;
    room.evaluated = true;
    for (float& band : room.sendGain) band = 0.5f;
    room.directGain = 1.0f;
    room.directCutoff = 0.9f;
    efx.applyLoopbackAcoustics(source, room, 1.0f);
    for (std::size_t i = 0; i < reverbs.size(); ++i) {
        float gain = 0.0f;
        alGetEffectf(reverbs[i], AL_EAXREVERB_GAIN, &gain);
        if (!(gain > 0.0f)) {
            std::fprintf(stderr, "[sends] FAILED: reverb band %zu did not come back after a "
                                 "measurement (gain=%g) - the mute is permanent\n", i, gain);
            ++failures;
        }
    }
    alDeleteSources(1, &source);

    efx.restoreCurrent(previous);
    efx.shutdown();

    if (failures == 0) std::printf("[sends] all four bands muted with no room, alive with one\n");
    return failures == 0 ? 0 : 1;
}
