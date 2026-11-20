# Resound DSP code review for SPZR

Resound was inspected as an implementation reference only. Its project and binaries remain untouched/frozen. The key finding is that its established FMOD DSP route and the newer custom-DSP/OpenAL bridge spike are two different maturity levels and must not be conflated.

## Reusable, already exercised FMOD graph pattern

Primary code: `/home/user/BedrockModdingStudy/forks/Resound-fork/src/audio/MasterDspRoute.cpp`, `FmodReverb.cpp`, and `SoundSources.cpp`.

- Runtime-resolve the FMOD C++ wrapper exports from the exact loaded `libfmod.so`, including `System::createDSPByType`, `DSP::getInfo/release`, `ChannelControl::addDSP/removeDSP`, and `System::getMasterChannelGroup`. This matches exports confirmed in SPZR's 1.26.52 binary.
- Prefer the actual `FMOD::System*` wrapper methods over the superficially similar C API: don't mix C opaque handles with C++ wrapper pointers.
- Discover built-in DSP types by creating candidates and reading each DSP's name; don't assume an enum number identifies the intended DSP for all FMOD versions.
- Discover DSP parameters by their FMOD-reported names, rather than guessing parameter indexes. Check result codes and read back accepted values where supported.
- Insert/remove/release on the game/control thread, bracket graph mutations with `System::lockDSP/unlockDSP`, and check `getNumDSPs` before/after so `addDSP` success is not mistaken for proof of audible routing.
- Inspect the actual channel-group tree. A master insert is reliable coverage but can affect menu/UI/music; category/world-only insertion needs conservative classification. Resound's UI parking logic demonstrates why a group-level delay/effect can duplicate a UI click before the next update.
- Retain baseline/ownership state and remove/release owned DSPs on teardown. Retry a missing group/engine at lifecycle-safe points; roll back failed inserts.
- Use FMOD's `getSoftwareFormat` and buffer-size queries only after initialization, accept a positive reported rate, and keep the OpenAL path inactive on errors/zero. Do not infer the rate from the Android output device.

Resound source uses FMOD's built-in Echo/Reverb/Lowpass DSPs and/or FMOD reverb-instance sends. This is useful evidence about FMOD graph editing, parameter discovery, group routing, source classification, and lifecycle. It is **not** evidence that an OpenAL Soft custom DSP callback has been attached successfully.

## Resound OpenAL custom DSP spike: useful scaffolding, not yet trusted as the SPZR callback

Files: `experiments/openal-fmod-bridge/fmod_dsp_description.hpp`, `fmod_dsp_runtime.*`, `fmod_openal_read_callback.*`, `openal_wet_worker.*`, `pcm_ring.hpp`.

- Positives: a fixed-capacity SPSC PCM ring, worker-owned OpenAL context, loopback+EFX availability checks, FMOD dry copy first, bounded frame chunks, attach rollback and explicit detach functions, and no FMOD API calls from the OpenAL worker.
- Evidence: Resound's bridge README documents host EFX loopback and PCM-ring tests as passing, but says DSP symbol resolution/audible wet output remain device-unverified. The current ring test was re-run and passes. The full Resound host suite also passes 1,171 checks when `-Werror` is relaxed; the unmodified runner currently stops on two unused-variable warnings (the menu audit itself passes). These are host checks, not Android DSP attachment evidence.
- Do not copy the prototype’s `pluginsdkversion=110` or guessed callback lifecycle as confirmed target ABI. The public mirrored header at `/tmp/fmod_dsp_public.h` reports SDK 110 and the expected AArch64 layout (read callback offset 72, parameter-description pointer 104, userdata 184, struct size 216); a local standalone C++ static-assert check passes for that layout. The mirror is not an official target SDK header, and `libfmod.so` exports alone do not prove its callback ABI. Exact SDK/runtime compatibility and an on-device pass-through probe remain required before attaching a custom DSP.
- Do not copy the present `FmodOpenALReadCallback` wet timing unchanged: it submits a block then immediately reads from an asynchronous worker's wet ring. There is no sequence/block-key validation, so it may return prior audio or partial/empty wet data; a worker cannot promise same-block wet without waiting. SPZR needs explicit frame/sequence alignment, a consciously chosen bounded latency policy, and all-or-dry complete-block fail-open.
- `FmodDspRuntime`'s explicit `detach()` is the path to learn from; its destructor alone does not remove/release the DSP graph node, so production ownership must always run a successful detach before destruction.
- Per the project real-time constraints, no callback may allocate, block, wait, call OpenAL, log, or access the world. The current prototype's processing and worker design is not yet validated to meet all these constraints.

## SPZR decision

Use Resound's **proven graph-control patterns** as a guide for setting up and cleaning up FMOD nodes, and its separate custom-DSP file as a checklist of API pieces to validate. Implement the exact SPR acoustic model on OpenAL Soft; keep actual OpenAL Soft EFX as the effects engine. Before integrating the custom PCM bridge, verify the FMOD description/callback ABI and block semantics on the exact target binary, then ensure sequence-aligned complete-block output and deterministic dry fallback.
