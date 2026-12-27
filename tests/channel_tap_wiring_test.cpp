// Guards the wiring that makes per-source rendering possible at all.
//
// The device has reported "per-source renderer stopped (rendered=0, dropped=0)" in every
// single session. The renderer was not broken: FmodChannelTap::attach() existed, worked,
// and was never called by anything. No channel ever carried a tap, so the mixer never
// handed the renderer a block, so rendered stayed 0 forever.
//
// Attaching a tap needs only a Channel pointer and a System pointer - both available in
// the playSound wrapper, with no world query involved. That is why this could be fixed
// while occlusion is still blocked on the dead solid-block signature.
//
// This test pins the two properties that matter:
//   1. attaching on a channel produces a live tap (so the wiring is real)
//   2. the same channel attached twice does not create a second tap (FMOD reuses
//      Channel objects, so a duplicate would double the audio and leak a DSP)

#include <cstdio>
#include <cstring>

#include <dlfcn.h>

#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceOcclusion.hpp"

// Attach-order probe exported by the fake FMOD runtime (tests/fake_fmod_runtime.cpp).
// addDSP(-1) appends at the tail, so attach order IS processing order. Resolved with
// dlsym: the fake is dlopen()ed by every test, never linked.
using AttachOrderFn = int (*)(void* owner, int ordinal, char* out, int cap);
AttachOrderFn g_attachOrder = nullptr;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[tapwire] FAILED: %s\n", what);
        ++failures;
    }
}

// Name of the nth DSP attached to `owner`, or "" when there is no such entry.
const char* attachedName(void* owner, int ordinal) {
    static char buffer[64];
    buffer[0] = '\0';
    if (g_attachOrder == nullptr ||
        g_attachOrder(owner, ordinal, buffer, static_cast<int>(sizeof(buffer))) < 0) {
        buffer[0] = '\0';
    }
    return buffer;
}

int attachedCount(void* owner) {
    int count = 0;
    while (attachedName(owner, count)[0] != '\0') ++count;
    return count;
}

}  // namespace

int main() {
    // The tap resolves libfmod.so by dlopen(RTLD_NOLOAD), exactly as on device. The test
    // binary must therefore have the fake runtime loaded first, or resolution fails and
    // every assertion below fails for a reason unrelated to the code under test.
    void* fake = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (fake == nullptr) {
        std::fprintf(stderr, "[tapwire] fake FMOD runtime did not load: %s\n", dlerror());
        return 1;
    }

    // The fake FMOD runtime provides the createDSP/addDSP entry points the tap resolves
    // at runtime, exactly as libfmod.so does on device.
    auto* fakeSystem = reinterpret_cast<void*>(0x1000);
    auto* channelA = reinterpret_cast<void*>(0x2000);
    auto* channelB = reinterpret_cast<void*>(0x3000);

    g_attachOrder = reinterpret_cast<AttachOrderFn>(dlsym(fake, "sprFakeAttachOrder"));
    expect(g_attachOrder != nullptr, "the fake runtime exposes the DSP attach-order log");

    const std::uint32_t first = sprbedrock::audio::FmodChannelTap::attach(fakeSystem, channelA,
                                                                        nullptr);
    expect(first != 0, "attaching to a channel must produce a live tap id");

    const auto afterFirst = sprbedrock::audio::FmodChannelTap::status();
    expect(afterFirst.activeTaps == 1, "one channel means one active tap");
    expect(afterFirst.attachFailures == 0, "the attach must not have failed");

    // Idempotent for the same channel. FMOD reuses Channel objects; attaching twice
    // would add a second DSP to the same channel and render its audio twice.
    const std::uint32_t again = sprbedrock::audio::FmodChannelTap::attach(fakeSystem, channelA,
                                                                        nullptr);
    expect(again == first, "re-attaching the same channel returns the same tap");
    expect(sprbedrock::audio::FmodChannelTap::status().activeTaps == 1,
           "re-attaching the same channel must not create a second tap");

    // A different channel gets its own tap. This is the whole point: per-source
    // rendering needs each channel separate, which is exactly what the master bus
    // destroys by summing.
    const std::uint32_t second = sprbedrock::audio::FmodChannelTap::attach(fakeSystem, channelB,
                                                                         nullptr);
    expect(second != 0 && second != first, "a different channel gets a distinct tap");
    expect(sprbedrock::audio::FmodChannelTap::status().activeTaps == 2,
           "two channels means two active taps");

    // Detaching retires exactly one.
    sprbedrock::audio::FmodChannelTap::detach(second);
    expect(sprbedrock::audio::FmodChannelTap::status().activeTaps == 1,
           "detach retires one tap");

    // Null arguments must be refused rather than counted as a failure path that retries
    // forever.
    expect(sprbedrock::audio::FmodChannelTap::attach(nullptr, channelA, nullptr) == 0,
           "a null system is refused");
    expect(sprbedrock::audio::FmodChannelTap::attach(fakeSystem, nullptr, nullptr) == 0,
           "a null channel is refused");

    // --- DSP chain order ------------------------------------------------------
    // The tap zeroes a channel whenever HRTF owns the sound and returns that audio
    // from the OpenAL renderer instead. addDSP(-1) appends at the TAIL, so an
    // occlusion/Doppler DSP attached after the tap only ever processes silence: with
    // RT audio enabled every sound plays unmuffled and without Doppler. Occlusion must
    // therefore be UPSTREAM of the tap on both attach paths.
    auto* channelC = reinterpret_cast<void*>(0x4000);
    auto* channelD = reinterpret_cast<void*>(0x5000);

    // (1) New-channel path (FmodSourceTap's playSound hook): occlusion first, tap last.
    sprbedrock::audio::FmodSourceOcclusion::setArmed(true);
    expect(sprbedrock::audio::FmodSourceOcclusion::attach(fakeSystem, channelC),
           "occlusion attaches to a fresh 3D channel");
    expect(sprbedrock::audio::FmodChannelTap::attach(fakeSystem, channelC, nullptr) != 0,
           "the tap attaches to the same fresh channel");
    expect(attachedCount(channelC) == 2, "the fresh channel carries exactly two DSPs");
    expect(std::strcmp(attachedName(channelC, 0), "SPZR Source Occlusion") == 0,
           "occlusion is attached before the tap");
    expect(std::strcmp(attachedName(channelC, 1), "SPZR Channel Tap") == 0,
           "the tap is the last DSP in the chain");

    // (2) Adoption path (music disc / occlusion enabled mid-sound): the tap already
    // exists, so attaching occlusion afterwards must move the tap back behind it.
    expect(sprbedrock::audio::FmodChannelTap::attach(fakeSystem, channelD, nullptr) != 0,
           "the tap attaches first on the adopted channel");
    expect(sprbedrock::audio::FmodSourceOcclusion::attach(fakeSystem, channelD),
           "occlusion adopts a channel that already carries a tap");
    const int adopted = attachedCount(channelD);
    expect(adopted >= 2, "the adopted channel ends up with both DSPs");
    expect(std::strcmp(attachedName(channelD, adopted - 1), "SPZR Channel Tap") == 0,
           "an adopted channel's tap is moved back to the tail");
    expect(std::strcmp(attachedName(channelD, adopted - 2), "SPZR Source Occlusion") == 0,
           "occlusion stays upstream of the adopted tap");
    sprbedrock::audio::FmodSourceOcclusion::setArmed(false);

    sprbedrock::audio::FmodChannelTap::detach(first);

    dlclose(fake);

    if (failures == 0) std::printf("[tapwire] channel taps attach, dedupe and detach\n");
    return failures == 0 ? 0 : 1;
}
