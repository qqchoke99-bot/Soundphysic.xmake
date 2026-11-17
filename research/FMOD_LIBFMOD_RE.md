# `libfmod.so` reverse-engineering notes — Bedrock 1.26.52

Date of audit: 2026-11-04. This is the first static ABI pass, not a claim that every internal routine has been completely decompiled or runtime-verified.

## Specimen and reproducibility

- File: `BedrockModdingStudy/binaries/1.26.52/libfmod.so`
- ELF: 64-bit little-endian AArch64 Android shared object, minimum Android 21; stripped.
- Build ID: `4b8a6d0f35523701689a1db408d649a9`
- SHA-256: `cccad0a7e5cd5c975bb40979c418a66ca8448536549ff5ca352826180c605a6e`
- `readelf --dyn-syms`: 415 defined `FMOD_*` C entry points and 371 defined `_ZN4FMOD...` C++ wrapper entries.
- Dependencies include Android libc/log, `libdl`, `libm`, and `libstdc++`. This is not a host-native `.so` and should not be called from a desktop test executable.

## Confirmed effect/DSP creation and routing path

The library exports the needed wrapper methods and C facade methods. Symbol names were read directly from this exact binary; representative wrapper symbols were demangled and AArch64 entry points disassembled.

| Purpose | Export / demangled method | Address in this file |
|---|---|---:|
| Create a custom DSP from a `FMOD_DSP_DESCRIPTION` | `_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE` / `FMOD::System::createDSP(...)` | `0x0dd84c`, 100 bytes |
| Attach DSP at chain index to a channel or group | `_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE` / `FMOD::ChannelControl::addDSP(int, FMOD::DSP*)` | `0x0d0c24`, 104 bytes |
| Detach DSP | `_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE` | exported |
| Destroy DSP object | `_ZN4FMOD3DSP7releaseEv` | exported |
| DSP callback setter (alternative to description callbacks, details need runtime/API verification) | `_ZN4FMOD3DSP11setCallbackEPF11FMOD_RESULTP8FMOD_DSP22FMOD_DSP_CALLBACK_TYPEPvE` | `0x0d3c00`, 92 bytes |
| Get master channel group | `_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE` | `0x0ddf9c` |
| Serialize graph edits | `_ZN4FMOD6System7lockDSPEv`, `_ZN4FMOD6System9unlockDSPEv` | both exported |
| Query negotiated software rate | `_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_` | `0x0db450`, 112 bytes |
| Query DSP frame quantum/scheduling | `_ZN4FMOD6System16getDSPBufferSizeEPjPi` | exported |
| Query output backend | `_ZN4FMOD6System9getOutputEP15FMOD_OUTPUTTYPE` | exported |
| Query 3-D units/settings | `_ZN4FMOD6System13get3DSettingsEPfS1_S1_` | exported |

The ordinary C wrapper exports also include `FMOD_System_CreateDSP`, `FMOD_System_GetMasterChannelGroup`, `FMOD_System_GetSoftwareFormat`, `FMOD_System_GetDSPBufferSize`, `FMOD_ChannelGroup_AddDSP`, `FMOD_Channel_AddDSP`, `FMOD_DSP_SetCallback`, `FMOD_DSP_SetBypass`, and `FMOD_DSP_SetActive`. Do not mix the C API's opaque `FMOD_SYSTEM*` types with C++ wrapper object pointers: they are separate interfaces even if both refer to the same engine instance.

### ABI observations

- AArch64 uses the platform procedure-call convention: member `this` arrives in `x0`; subsequent method parameters arrive in `x1`, `x2`, etc. The `createDSP` prologue saves its second/third arguments from `x1` and `x2`, agreeing with `(this, description, outDSP)`.
- The `addDSP` prologue saves `x2` (DSP pointer) and `w1` (index), agreeing with `(this, index, dsp)`.
- `getSoftwareFormat` saves pointers from `x1` and `x2`; its exported signature demangles to `(this, int*, FMOD_SPEAKERMODE*, int*)`.
- Wrapper return values are 32-bit `FMOD_RESULT`/integer results. Treat nonzero as failure and never assume a call worked because the symbol exists.
- `getSoftwareFormat` is the rate authority only after initialization. A zero/error result means the effects backend must remain inactive; never substitute a guessed rate.

## What "connect it as an effect" means for SPZR

A custom FMOD DSP can be created from a correctly laid out DSP description, then inserted with `ChannelControl::addDSP` on a sound channel or group. Its callback is one possible PCM transfer boundary, but this is only the **OpenAL-first hybrid fallback**, not SPZR's preferred end state. It is distinct from FMOD's built-in Reverb DSP and its `setReverbProperties` send API.

SPZR's priority is a full OpenAL Soft playback path if Bedrock can safely surrender FMOD's physical output and the complete sound lifecycle can be represented in OpenAL. The current binary inspection does not establish that. See `../AUDIO_ARCHITECTURE.md` for the feasibility questions.

If full replacement is infeasible, FMOD may remain only as the game-compatibility boundary:

1. Per-channel/source taps retain source ID, category/name, position, and PCM, feeding bounded queues and an OpenAL Soft renderer.
2. Bedrock game-thread hooks publish listener/world/block/fluid snapshots and update upstream SPR environment values outside audio callbacks.
3. OpenAL Soft EFX/DSP owns SPR direct filtering, auxiliary reverb sends/bands, and related effects. No FMOD built-in effect substitutes for SPR behavior.
4. Preserve the complete original FMOD dry block whenever the OpenAL route cannot safely provide a correctly aligned block.
5. FMOD mixer callbacks must do bounded, preallocated, nonblocking work only: no allocations, I/O, world access, contended locks, or logging.

Loopback can provide internal rendering, but a worker cannot return newly rendered wet data for the exact same FMOD block without waiting. Any asynchronous hybrid route requires explicit bounded latency and frame/sequence alignment. No deliberate audio stalls should be used for validation.

## Resound comparison

The Resound DSP sources were also reviewed; see `research/RESOUND_DSP_REUSE_NOTES.md`. Its established FMOD graph path is the practical reference for symbol resolution, DSP creation/inspection/insertion, parameter discovery, mixer-group routing, graph locking, and teardown. That path uses FMOD's built-in DSPs/reverb sends. The separate OpenAL bridge spike uses a hand-written custom DSP description and asynchronous PCM callback; its README still marks device DSP resolution/audibility as unverified, so it is not yet proof of the callback ABI.

## Not proven yet / next RE steps

- Exact `FMOD_DSP_DESCRIPTION` layout and field semantics for this FMOD build have not been proven from the stripped implementation or exercised on-device. Do not treat the earlier Resound experiment's hand-written struct as verified ABI.
- Need to inspect the `createDSP` inner call path and callback dispatch to establish whether this build invokes `read`, `process`, or `process`-with-buffer-array, and confirm input/output format, in-place semantics, channel count, callback return semantics, and lifecycle callback order.
- Need a safe arm64 runtime probe on the target FMOD version: query version, rate, speaker mode, DSP block size; create a pass-through diagnostic DSP; insert/remove it under `lockDSP`/`unlockDSP`; verify exact one-block dry output and bypass behavior. Use deterministic fault injection, never a forced stall.
- Need inspect the game's caller/hook sites to identify reliable `FMOD::System*`, per-channel creation/lifetime and source metadata. This `libfmod.so` alone cannot reveal Bedrock's source ID/name/position policy.
- The binary provides DSP symbols but does not, by itself, validate the custom DSP description's byte layout. Obtain a matching FMOD SDK/header or infer the struct with additional disassembly and a runtime probe before enabling a non-dry effect.
