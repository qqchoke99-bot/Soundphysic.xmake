#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
struct DspDescription;
struct DspState { void* instance; void* pluginData; };
struct FmodVector { float x, y, z; };
using ReadCallback = std::int32_t (*)(DspState*, float*, float*, unsigned int, int, int*);
struct DspDescription {
    std::uint32_t sdk;
    char name[32];
    std::uint32_t version;
    int inputs;
    int outputs;
    void* create;
    void* release;
    void* reset;
    ReadCallback read;
    void* process;
    void* position;
    int parameters;
    void* parameterDescriptions;
    void* setFloat;
    void* setInt;
    void* setBool;
    void* setData;
    void* getFloat;
    void* getInt;
    void* getBool;
    void* getData;
    void* shouldProcess;
    void* userData;
    void* registerSystem;
    void* deregisterSystem;
    void* mixSystem;
};

struct FakeDsp {
    // Retain caller's description pointer just as real FMOD does.
    const DspDescription* description = nullptr;
    bool inUse = false;
    bool attached = false;
    void* owner = nullptr;
    void* pluginData = nullptr;
};

struct FakeChannelState {
    void* channel = nullptr;
    float pitch = 1.0f;
    bool paused = false;
    bool has3D = false;
    FmodVector pos{};
    FmodVector vel{};
    float minDistance = 1.0f;
    float maxDistance = 1.0e7f;
    std::uint32_t setPitchCalls = 0;
};

constexpr std::size_t kMaxFakeDsps = 128;
constexpr std::size_t kMaxFakeChannels = 128;

int g_system = 0;
int g_master = 0;
std::array<FakeDsp, kMaxFakeDsps> g_dsps{};
FakeDsp* g_lastAttachedDsp = nullptr;
std::array<FakeChannelState, kMaxFakeChannels> g_channels{};
int g_lastOutputChannels = 0;
int g_sampleRate = 48000;
std::uintptr_t g_finishedBelow = 0;

FakeChannelState* findOrCreateChannel(void* ch, bool create) {
    if (!ch) return nullptr;
    FakeChannelState* freeSlot = nullptr;
    for (auto& c : g_channels) {
        if (c.channel == ch) return &c;
        if (!freeSlot && c.channel == nullptr) freeSlot = &c;
    }
    if (!create || !freeSlot) return nullptr;
    *freeSlot = FakeChannelState{};
    freeSlot->channel = ch;
    freeSlot->pitch = 1.0f;
    return freeSlot;
}

FakeDsp* findAttachedDspForChannel(void* ch) {
    if (!ch) return nullptr;
    for (auto& d : g_dsps) {
        if (d.inUse && d.attached && d.owner == ch) return &d;
    }
    return nullptr;
}

std::int32_t runDsp(FakeDsp* dsp, const float* in, float* out,
                    unsigned int frames, int channels) {
    if (!dsp || !dsp->inUse || !dsp->attached || !dsp->description ||
        !dsp->description->read) {
        return -1;
    }
    DspState state{dsp, dsp->pluginData};
    int outputChannels = 0;
    const auto result = dsp->description->read(
        &state, const_cast<float*>(in), out, frames, channels, &outputChannels);
    g_lastOutputChannels = outputChannels;
    return result;
}
} // namespace

extern "C" void* fakeFmodSystem() { return &g_system; }
extern "C" bool fakeFmodDspAttached() {
    for (const auto& d : g_dsps) {
        if (d.inUse && d.attached) return true;
    }
    return false;
}
extern "C" void fakeFmodSetSampleRate(int rate) { g_sampleRate = rate > 0 ? rate : 48000; }
extern "C" void fakeFmodSetFinishedBelow(std::uintptr_t threshold) { g_finishedBelow = threshold; }
extern "C" std::int32_t fakeFmodProcess(const float* in, float* out,
                                        unsigned int frames, int channels) {
    FakeDsp* target = g_lastAttachedDsp;
    if (!target || !target->inUse || !target->attached) {
        target = nullptr;
        for (auto& d : g_dsps) {
            if (d.inUse && d.attached) target = &d;
        }
    }
    return runDsp(target, in, out, frames, channels);
}
extern "C" std::int32_t fakeFmodProcessChannel(void* ch, const float* in, float* out,
                                               unsigned int frames, int channels) {
    return runDsp(findAttachedDspForChannel(ch), in, out, frames, channels);
}
// Runs EVERY attached DSP on `ch`, outputting silence when `ch` is paused.
// Traversal is pool (creation) order, not FMOD's attach order: the two DSPs here are a
// pass-through tap plus a linear filter, and the tap only ever mutes when a live HRTF
// renderer owns the channel - which cannot happen on host stubs - so the result is
// identical either way. Real chains are ordered occlusion/Doppler FIRST, tap LAST
// (see channel_tap_wiring_test.cpp, which pins that ordering directly).
extern "C" std::int32_t fakeFmodProcessChannelChain(void* ch, const float* in, float* out,
                                                    unsigned int frames, int channels) {
    if (!ch || !in || !out || channels <= 0) return -1;
    const std::size_t samples =
        static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels);
    if (const auto* s = findOrCreateChannel(ch, false); s != nullptr && s->paused) {
        std::memset(out, 0, samples * sizeof(float));
        return 0;
    }
    std::memmove(out, in, samples * sizeof(float));
    for (auto& d : g_dsps) {
        if (!d.inUse || !d.attached || d.owner != ch) continue;
        const auto rc = runDsp(&d, out, out, frames, channels);
        if (rc != 0) return rc;
    }
    return 0;
}
// Runs strictly the master channel-group DSP (never intercepted by later channel DSPs).
extern "C" std::int32_t fakeFmodProcessMaster(const float* in, float* out,
                                              unsigned int frames, int channels) {
    FakeDsp* master = nullptr;
    for (auto& d : g_dsps) {
        if (d.inUse && d.attached && d.owner == &g_master) master = &d;
    }
    return runDsp(master, in, out, frames, channels);
}
extern "C" int fakeFmodLastOutputChannels() { return g_lastOutputChannels; }

extern "C" void fakeFmodSetChannelPitch(void* ch, float pitch) {
    if (auto* s = findOrCreateChannel(ch, true)) s->pitch = pitch;
}
extern "C" float fakeFmodGetChannelPitch(void* ch) {
    if (const auto* s = findOrCreateChannel(ch, false)) return s->pitch;
    return 1.0f;
}
extern "C" std::uint32_t fakeFmodGetSetPitchCalls(void* ch) {
    if (const auto* s = findOrCreateChannel(ch, false)) return s->setPitchCalls;
    return 0;
}
extern "C" void fakeFmodSetChannelPaused(void* ch, bool paused) {
    if (auto* s = findOrCreateChannel(ch, true)) s->paused = paused;
}
extern "C" void fakeFmodSetChannel3D(void* ch, float x, float y, float z,
                                     float vx, float vy, float vz) {
    if (auto* s = findOrCreateChannel(ch, true)) {
        s->has3D = true;
        s->pos = {x, y, z};
        s->vel = {vx, vy, vz};
    }
}
extern "C" void fakeFmodSetChannel3DMinMaxDistance(void* ch, float minDistance,
                                                   float maxDistance) {
    if (auto* s = findOrCreateChannel(ch, true)) {
        s->minDistance = minDistance;
        s->maxDistance = maxDistance;
    }
}
extern "C" void fakeFmodResetChannels() {
    for (auto& c : g_channels) c = FakeChannelState{};
    g_finishedBelow = 0;
}

extern "C" int fakeGetSoftwareFormat(void*, int* rate, int* speakerMode, int* rawSpeakers)
    __asm__("_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_");
extern "C" int fakeGetSoftwareFormat(void*, int* rate, int* speakerMode, int* rawSpeakers) {
    if (!rate || !speakerMode || !rawSpeakers) return 3;
    *rate = g_sampleRate; *speakerMode = 2; *rawSpeakers = 2; return 0;
}
extern "C" int fakeGetMaster(void*, void** group)
    __asm__("_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE");
extern "C" int fakeGetMaster(void*, void** group) {
    if (!group) return 3;
    *group = &g_master;
    return 0;
}
extern "C" int fakeCreateDsp(void*, const DspDescription* desc, void** out)
    __asm__("_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE");
extern "C" int fakeCreateDsp(void*, const DspDescription* desc, void** out) {
    if (!desc || !desc->read || !out || desc->sdk != 110) return 3;
    FakeDsp* slot = nullptr;
    for (auto& d : g_dsps) {
        if (!d.inUse) { slot = &d; break; }
    }
    if (!slot) return 3;
    *slot = FakeDsp{};
    slot->description = desc;
    slot->inUse = true;
    DspState state{slot, nullptr};
    if (desc->create != nullptr) {
        auto create = reinterpret_cast<std::int32_t (*)(DspState*)>(desc->create);
        if (create(&state) != 0) {
            *slot = FakeDsp{};
            return 3;
        }
    }
    slot->pluginData = state.pluginData;
    *out = slot;
    return 0;
}
extern "C" int fakeAddDsp(void* owner, int index, void* dsp)
    __asm__("_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE");
// Attach-order log. addDSP(-1) appends at the tail, so the order in which DSPs are
// attached to a channel IS the order they process audio. Tests pin that the occlusion
// DSP sits upstream of the channel tap: the tap zeroes the channel whenever HRTF owns
// the sound, so anything attached after it only ever sees silence.
struct FakeAttachRecord {
    void* owner = nullptr;
    const char* name = "";
};
constexpr int kFakeAttachLogCap = 64;
FakeAttachRecord g_attachLog[kFakeAttachLogCap];
int g_attachLogCount = 0;

extern "C" int sprFakeAttachOrder(void* owner, int ordinal, char* out, int cap);
extern "C" int sprFakeAttachOrder(void* owner, int ordinal, char* out, int cap) {
    if (owner == nullptr || out == nullptr || cap <= 0 || ordinal < 0) return -1;
    int seen = 0;
    for (int i = 0; i < g_attachLogCount; ++i) {
        if (g_attachLog[i].owner != owner) continue;
        if (seen++ != ordinal) continue;
        const char* name = g_attachLog[i].name != nullptr ? g_attachLog[i].name : "";
        int len = 0;
        for (; name[len] != '\0' && len < cap - 1; ++len) out[len] = name[len];
        out[len] = '\0';
        return len;
    }
    return -1;
}

extern "C" void sprFakeAttachLogClear(void);
extern "C" void sprFakeAttachLogClear(void) { g_attachLogCount = 0; }

extern "C" int fakeAddDsp(void* owner, int index, void* dsp) {
    if (!dsp || index != -1) return 3;
    auto* d = static_cast<FakeDsp*>(dsp);
    if (!d->inUse) return 3;
    d->attached = true;
    d->owner = owner;
    g_lastAttachedDsp = d;
    if (g_attachLogCount < kFakeAttachLogCap) {
        g_attachLog[g_attachLogCount].owner = owner;
        g_attachLog[g_attachLogCount].name =
            (d->description != nullptr && d->description->name[0] != '\0')
                ? d->description->name : "";
        ++g_attachLogCount;
    }
    return 0;
}
extern "C" int fakeRemoveDsp(void*, void* dsp)
    __asm__("_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE");
extern "C" int fakeRemoveDsp(void*, void* dsp) {
    if (!dsp) return 3;
    auto* d = static_cast<FakeDsp*>(dsp);
    d->attached = false;
    d->owner = nullptr;
    if (g_lastAttachedDsp == d) g_lastAttachedDsp = nullptr;
    return 0;
}
extern "C" int fakeReleaseDsp(void* dsp) __asm__("_ZN4FMOD3DSP7releaseEv");
extern "C" int fakeReleaseDsp(void* dsp) {
    if (!dsp) return 3;
    auto* d = static_cast<FakeDsp*>(dsp);
    if (g_lastAttachedDsp == d) g_lastAttachedDsp = nullptr;
    *d = FakeDsp{};
    return 0;
}
extern "C" int fakeLock(void*) __asm__("_ZN4FMOD6System7lockDSPEv");
extern "C" int fakeLock(void*) { return 0; }
extern "C" int fakeUnlock(void*) __asm__("_ZN4FMOD6System9unlockDSPEv");
extern "C" int fakeUnlock(void*) { return 0; }
extern "C" int fakeIsPlaying(void* ch, bool* playing)
    __asm__("_ZN4FMOD14ChannelControl9isPlayingEPb");
extern "C" int fakeIsPlaying(void* ch, bool* playing) {
    if (!playing) return 3;
    const auto id = reinterpret_cast<std::uintptr_t>(ch);
    *playing = !(g_finishedBelow != 0 && id < g_finishedBelow);
    return 0;
}
extern "C" int fakeGetPaused(void* ch, bool* paused)
    __asm__("_ZN4FMOD14ChannelControl9getPausedEPb");
extern "C" int fakeGetPaused(void* ch, bool* paused) {
    if (!paused) return 3;
    const auto* s = findOrCreateChannel(ch, false);
    *paused = (s != nullptr) ? s->paused : false;
    return 0;
}
extern "C" int fakeSetPitch(void* ch, float pitch)
    __asm__("_ZN4FMOD14ChannelControl8setPitchEf");
extern "C" int fakeSetPitch(void* ch, float pitch) {
    if (!ch || pitch <= 0.0f) return 3;
    auto* s = findOrCreateChannel(ch, true);
    if (!s) return 3;
    s->pitch = pitch;
    ++s->setPitchCalls;
    return 0;
}
extern "C" int fakeGetPitch(void* ch, float* pitch)
    __asm__("_ZN4FMOD14ChannelControl8getPitchEPf");
extern "C" int fakeGetPitch(void* ch, float* pitch) {
    if (!ch || !pitch) return 3;
    const auto* s = findOrCreateChannel(ch, false);
    *pitch = (s != nullptr) ? s->pitch : 1.0f;
    return 0;
}
extern "C" int fakeGet3DAttributes(void* ch, FmodVector* pos, FmodVector* vel)
    __asm__("_ZN4FMOD14ChannelControl15get3DAttributesEP11FMOD_VECTORS2_");
extern "C" int fakeGet3DAttributes(void* ch, FmodVector* pos, FmodVector* vel) {
    const auto* s = findOrCreateChannel(ch, false);
    if (!s || !s->has3D) return 30;
    if (pos) *pos = s->pos;
    if (vel) *vel = s->vel;
    return 0;
}
extern "C" int fakeGet3DMinMaxDistance(void* ch, float* minDistance, float* maxDistance)
    __asm__("_ZN4FMOD14ChannelControl19get3DMinMaxDistanceEPfS1_");
extern "C" int fakeGet3DMinMaxDistance(void* ch, float* minDistance, float* maxDistance) {
    if (!ch || !minDistance || !maxDistance) return 30;
    const auto* s = findOrCreateChannel(ch, false);
    *minDistance = s ? s->minDistance : 1.0f;
    *maxDistance = s ? s->maxDistance : 1.0e7f;
    return 0;
}
