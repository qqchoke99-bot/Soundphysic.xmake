# SPZR FMOD custom-DSP ABI status

Date: 2026-11-04

## Confirmed

- Target runtime file: `binaries/1.26.52/libfmod.so`, Build ID `4b8a6d0f35523701689a1db408d649a9`.
- The target exports the FMOD C++ wrappers needed for graph control, including `System::createDSP(FMOD_DSP_DESCRIPTION const*, FMOD::DSP**)`, `System::getSoftwareFormat`, `System::lockDSP/unlockDSP`, `ChannelControl::addDSP/removeDSP`, `DSP::setUserData/getUserData/release`.
- OpenAL Soft is already built from source as a static library and linked into the Android SPZR shared object. The existing `ModMain.cpp` probe references its ALC entry points, so the linker retains it. The final mod has no `libopenal.so` runtime dependency; OpenAL Soft is bundled inside the mod. This only verifies packaging/runtime presence—not an audible FMOD-to-OpenAL route.
- The public FMOD DSP-description documentation gives the structure fields and callback positions used by the header in this project. A local 64-bit C++ layout check passes: `read` offset 72, `parameterDescriptions` offset 104, `userData` offset 184, total size 216. Reference: https://bobthenameless.github.io/fmod-studio-docs/generated/FMOD_DSP_DESCRIPTION.html
- This supports the expected data layout, but does not prove the target runtime's SDK version or callback semantics on-device.

## Not confirmed / do not imply

- The downloaded third-party header mirror says SDK version 110 but is not an official SDK distribution; do not treat the SDK number as verified for the target.
- No custom DSP has been created or attached to the target system. No pass-through callback has been run on-device.
- No FMOD-to-OpenAL PCM bridge, per-source EFX processing, audible effect, or installable EFX beta is complete.
- The installed v0.1.1-alpha remains instrumentation-only. Its source hooks can attach; its own log explicitly says the effects route is disabled.

## Required before the one authorized beta

1. Validate the callback ABI and create/attach/detach lifecycle with a pass-through DSP on the exact Android runtime. Confirm FMOD result codes, master graph membership, callback channel/length behavior, clean detach, and original dry audio.
2. Implement a bounded, sequence-aligned bridge that never blocks, allocates, logs, touches OpenAL, or accesses world state in FMOD's mixer callback; complete-block dry fallback must be deterministic.
3. Connect the world/source evaluation to an actual audible route and verify reverb/echo/occlusion behavior on-device. OpenAL EFX state cannot simply be applied to FMOD-owned sources; the bridge architecture must actually process the samples rather than only create EFX resources.
4. Build and package one genuine EFX-enabled beta. Do not substitute another hook/diagnostics-only package.
