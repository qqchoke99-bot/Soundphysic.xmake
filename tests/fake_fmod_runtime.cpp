#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
struct DspDescription;
struct DspState { void* instance; void* pluginData; };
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
    // Deliberately retain the caller's pointer, as FMOD may do. This catches a
    // stack-local descriptor that becomes invalid after createDSP returns.
    const DspDescription* description;
    bool hasDescription;
    void* pluginData;
};
int g_system = 0;
int g_master = 0;
FakeDsp g_dsp{};
bool g_active = false;
int g_lastOutputChannels = 0;
int g_sampleRate = 48000;
std::uintptr_t g_finishedBelow = 0;
}

extern "C" void* fakeFmodSystem() { return &g_system; }
extern "C" bool fakeFmodDspAttached() { return g_active; }
extern "C" void fakeFmodSetSampleRate(int rate) { g_sampleRate = rate > 0 ? rate : 48000; }
extern "C" void fakeFmodSetFinishedBelow(std::uintptr_t threshold) { g_finishedBelow = threshold; }
extern "C" std::int32_t fakeFmodProcess(const float* in, float* out,
                                          unsigned int frames, int channels) {
    if (!g_active || !g_dsp.hasDescription || !g_dsp.description ||
        !g_dsp.description->read) return -1;
    // DspState::pluginData is the per-instance pointer the real FMOD passes back to
    // the read callback. FmodSourceOcclusion stores its slot there; leaving it null
    // made the DSP bail out as "no slot" or dereference garbage.
    DspState state{&g_dsp, g_dsp.pluginData};
    int outputChannels = 0;
    const auto result = g_dsp.description->read(&state, const_cast<float*>(in), out, frames,
                                                  channels, &outputChannels);
    g_lastOutputChannels = outputChannels;
    return result;
}
extern "C" int fakeFmodLastOutputChannels() { return g_lastOutputChannels; }

extern "C" int fakeGetSoftwareFormat(void*, int* rate, int* speakerMode, int* rawSpeakers)
    __asm__("_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_");
extern "C" int fakeGetSoftwareFormat(void*, int* rate, int* speakerMode, int* rawSpeakers) {
    if (!rate || !speakerMode || !rawSpeakers) return 3;
    *rate = g_sampleRate; *speakerMode = 2; *rawSpeakers = 2; return 0;
}
extern "C" int fakeGetMaster(void*, void** group)
    __asm__("_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE");
extern "C" int fakeGetMaster(void*, void** group) { if (!group) return 3; *group = &g_master; return 0; }
extern "C" int fakeCreateDsp(void*, const DspDescription* desc, void** out)
    __asm__("_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE");
extern "C" int fakeCreateDsp(void*, const DspDescription* desc, void** out) {
    if (!desc || !desc->read || !out || desc->sdk != 110) return 3;
    // Real FMOD invokes the plugin's create() with the new DSP's state and expects
    // it to fill pluginData.
    FakeDsp created{};
    DspState state{&created, nullptr};
    created.description = desc;
    created.hasDescription = true;
    if (desc->create != nullptr) {
        auto create = reinterpret_cast<std::int32_t (*)(DspState*)>(desc->create);
        if (create(&state) != 0) return 3;
    }
    created.pluginData = state.pluginData;
    g_dsp = created;
    *out = &g_dsp;
    return 0;
}
extern "C" int fakeAddDsp(void*, int index, void* dsp)
    __asm__("_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE");
extern "C" int fakeAddDsp(void*, int index, void* dsp) {
    if (!dsp || index != -1) return 3;
    g_active = true;
    return 0;
}
extern "C" int fakeRemoveDsp(void*, void*)
    __asm__("_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE");
extern "C" int fakeRemoveDsp(void*, void*) { g_active = false; return 0; }
extern "C" int fakeReleaseDsp(void*) __asm__("_ZN4FMOD3DSP7releaseEv");
extern "C" int fakeReleaseDsp(void*) { g_dsp.hasDescription = false; g_dsp.description = nullptr; return 0; }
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
extern "C" int fakeGetPaused(void*, bool* paused)
    __asm__("_ZN4FMOD14ChannelControl9getPausedEPb");
extern "C" int fakeGetPaused(void*, bool* paused) {
    if (!paused) return 3;
    *paused = false;
    return 0;
}
