// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

// Minimal FMOD Core 2.02 DSP ABI declarations (Plugin SDK version 110).
// The callback and field order match the public 2.02 fmod_dsp.h layout; the
// AArch64 size/offset assertions are checked by the Android build.
namespace sprbedrock::audio::fmodabi {
using Result = std::int32_t;
struct DspState;
using CreateCallback = Result (*)(DspState*);
using ReleaseCallback = Result (*)(DspState*);
using ResetCallback = Result (*)(DspState*);
using ReadCallback = Result (*)(DspState*, float*, float*, unsigned int, int, int*);
using GenericCallback = void (*)();

struct DspDescription {
    std::uint32_t pluginSdkVersion;
    char name[32];
    std::uint32_t version;
    int numInputBuffers;
    int numOutputBuffers;
    CreateCallback create;
    ReleaseCallback release;
    ResetCallback reset;
    ReadCallback read;
    GenericCallback process;
    GenericCallback setPosition;
    int numParameters;
    void* parameterDescriptions;
    GenericCallback setParameterFloat;
    GenericCallback setParameterInt;
    GenericCallback setParameterBool;
    GenericCallback setParameterData;
    GenericCallback getParameterFloat;
    GenericCallback getParameterInt;
    GenericCallback getParameterBool;
    GenericCallback getParameterData;
    GenericCallback shouldProcess;
    void* userData;
    GenericCallback systemRegister;
    GenericCallback systemDeregister;
    GenericCallback systemMix;
};

struct DspState {
    void* instance;
    void* pluginData;
};

static_assert(sizeof(void*) == 8);
static_assert(std::is_standard_layout_v<DspDescription>);
static_assert(offsetof(DspDescription, read) == 72);
static_assert(offsetof(DspDescription, parameterDescriptions) == 104);
static_assert(offsetof(DspDescription, userData) == 184);
static_assert(sizeof(DspDescription) == 216);

} // namespace sprbedrock::audio::fmodabi
