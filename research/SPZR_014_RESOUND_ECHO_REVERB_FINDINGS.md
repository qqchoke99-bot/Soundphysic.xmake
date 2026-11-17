# SPZR 0.1.4: Resound Echo/Reverb inspection and required route

Inspected Resound-fork sources without modifying the frozen Resound project:
- `src/audio/EchoGate.hpp`
- `src/audio/MasterDspRoute.cpp`
- `src/audio/FmodReverb.cpp`
- `src/audio/ReverbProperties.hpp`

## Resound's menu-echo fix (inspect only; do not copy its effect engine)

Relevant sources: `Resound-fork/src/audio/FmodCommon.hpp`, `FmodReverb.cpp`, `MasterDspRoute.cpp`, `core/ScreenState.cpp`.

- Resound explicitly removed the old echo slap/per-channel echo-send route because menu bleed remained audible and the path could not be silenced reliably at zero. It uses its own FMOD Echo DSP instead; that architectural choice is NOT for SPZR.
- For source-aware exclusion, its `playSound` hook gets each new channel, asks FMOD for the channel mode (2D/3D), and obtains the sound ID. 2D channels and known UI/menu IDs (ui/menu/button/select/click/gui/screen/title/loading/dialog/toast, etc.) are excluded from world effects. It keeps a bounded census so an escaping UI sound is named/classified rather than guessed.
- For any group-level wet route that can still carry UI, it has two additional hard gates: park while a non-HUD game screen is open; fail closed while screen identity is unknown; and for 600 ms after a detected UI sound, park wet, zero Echo feedback, and shorten Reverb decay so effects cannot charge during the duck then spill out after it. The 600 ms exceeds its maximum delay plus the triggering click. It explicitly notes that simply muting wet is insufficient because internal delay/reverb state can keep accumulating and burst later.
- The important lesson for SPZR: classify the FMOD sound/channel to decide whether it qualifies for OpenAL EFX; then keep only the eligible source's OpenAL wet path. If SPZR's current bridge only sees a summed master PCM block, the source identity has already been lost—so the reliable safety fallback is to park/clear the whole wet route on a menu/UI event and while the overlay/screen is active, rather than expecting a master-level EFX to selectively ignore a click.

Resound does use a native FMOD DSP insertion elsewhere, but that is not the Echo/Efx engine SPZR is to adopt. Use only the source-selection, screen/unknown fail-closed, UI-event park, and tail/feedback-clearing lessons above.

Echo-specific behavior (`EchoGate.hpp` + `MasterDspRoute.cpp`):
- Echo can run only when enabled, the screen/audio route is safe (not parked for menu/UI), the acoustic target is active, area is not open, reflection amount is nonzero, and measured return exists (`echoEnergy > 0.0005`, `echoWetDb > -78 dB`). This avoids manufacturing repeats from a room/reverb verdict without real echo returns.
- It uses the real FMOD Echo DSP, not an EAX reverb slot named/treated as echo.
- Left/right delay are clamped to 10–300 ms; absent per-ear values fall back to the shared measured echo delay. Feedback is bounded 0–95%, and set to zero when disabled/parked so stale repeats cannot continue.
- Echo loudness is expressed as percent of source; linear wet gain is `percent * reflectionAmount / 100`, then converted to dB for FMOD's WETMIX. DRYMIX is kept at 0 dB so the effect adds repeats without reducing/changing the direct signal.
- Open sky is rejected; UI/menu sounds are parked/ducked so group-level routing does not echo clicks.

Reverb-specific behavior (`FmodReverb.cpp`):
- Reverb properties are not audible just because parameters were set. The master group's send to FMOD reverb instance 0 must be opened and read back; then actual channel groups/channels may also need routing.
- FMOD DSP Reverb is inserted as an actual node in the running graph; parameter acceptance and graph membership are verified.
- Wet units can be dB or millibels; baseline/readback determines conversion. Incorrect units can create inaudibility or excessive tails.

## User-provided OpenAL Soft source checked from Drive

Downloaded the user's folder contents to `/home/user/google_drive/openal-soft-master.zip` and `/home/user/google_drive/openal-soft-1.25.2-bin.zip`; source is now vendored at `vendor/openal-soft/` (488 files, source archive's CMake and licensing included). The source confirms built-in `AL_EFFECT_ECHO` and its distinct `AL_ECHO_DELAY`, `AL_ECHO_LRDELAY`, `AL_ECHO_DAMPING`, `AL_ECHO_FEEDBACK`, and `AL_ECHO_SPREAD` controls; Echo is not a missing feature in OpenAL Soft itself. The binary archive contains Windows DLLs, so Android must compile the C++ source for arm64. Use this upstream EFX implementation, not an improvised reverb-as-echo substitute.

## Upstream SPRM comparison and current SPZR EFX implementation

The recovered `upstream/SoundPhysicsRemastered` source shows four `ALC_MAX_AUXILIARY_SENDS` requested in `LibraryMixin.java` and four `ReverbParams` presets, all used as EAX Reverb bands. The available upstream snapshot has no `AL_EFFECT_ECHO` or `AL_ECHO_*` effect configuration calls. Its config comments describe echoes as a result of traced bounces/ducting; this supports the distinction between reflected-ray acoustics and a discrete EFX Echo DSP. The actual central `SoundPhysics.java` implementation is absent from this snapshot, so do not overstate this comparison as a complete upstream audit.

SPZR now has four EAX Reverb effects plus a separate OpenAL `AL_EFFECT_ECHO` and slot. Its requested slot mapping is Reverb band 0 → send 0, Echo → send 1, Reverb bands 1–3 → sends 2–4. EFX sends are parallel, not serial inserts; this mapping is an explicit routing/index convention and cannot mean Reverb's output is serially fed into Echo. OpenAL Soft `ALC_SOFT_loopback` and `ALC_EXT_EFX` were host-built and the SPZR loopback smoke test verified nonzero wet tails from both the Reverb and Echo source routes. Partial resource cleanup deletes each nonzero resource individually, and initialization now validates every generated effect/slot/filter ID.

The FMOD-to-OpenAL bridge implementation `.cpp`, per-source production routing implementation, root project build files, and Android NDK/toolchain remain absent from this workspace snapshot. `FmodMasterEfxBridge.hpp` alone does not establish that captured game audio is being classified or processed. This source state cannot produce a trustworthy 0.1.4 package or prove in-game menu exclusion.

## Current SPZR source work

- Added `src/audio/OpenAlEchoEligibility.hpp`: host-testable policy for measured-return Echo, explicit 3D-only sources, UI sound-ID exclusion, unknown/non-HUD screen fail-closed, open-area rejection, and a 600 ms UI-tail guard. It decides which source may feed OpenAL Soft Echo; it does not create/use an FMOD DSP.
- Extended `FmodSourceTap` to query the target FMOD `ChannelControl::getMode` and `Sound::getName` wrappers on playSound, and count explicit 3D candidates/UI-excluded/unknown channels with a monotonic UI-event timestamp. Verified both exact wrapper symbols exist in the matching 1.26.52 `libfmod.so`. `FmodSourceTap.cpp` compiles with strict host warnings; source-classification policy passes 10/10 tests.
- Limitation: the current saved SPZR workspace has no master bridge `.cpp`, per-source occlusion `.cpp/.hpp`, root `CMakeLists.txt`, or NDK/toolchain, so source selection is not yet wired into the OpenAL PCM path and this state cannot produce the Android package. Do not claim the route is fixed from these tests.

## Corrected 0.1.4 implementation direction (user constraint)

- **Keep OpenAL Soft EFX as the effects engine. Do not route the effects through native FMOD Reverb/Echo DSPs.** Resound is an investigation reference only: learn its Echo behavior/gating/parameter semantics, but do not copy its FMOD-DSP routing architecture.
- Fix the effect in SPZR's OpenAL Soft EFX path. Use a real OpenAL EFX Echo effect (`AL_EFFECT_ECHO`) and its own auxiliary slot, distinct from the EAX Reverb effects. Make route order explicit: Reverb send/slot first; Echo send/slot second. Do not emulate Echo by making extra EAX Reverb bands.
- Use the FMOD observations/hooks to identify and classify eligible source audio, but **not** to process it with FMOD DSPs: only feed world sound sources that are actually 3D/positioned and have measured reflection returns into the OpenAL Soft EFX route. Keep source identity/category and listener/source positions alongside PCM until eligibility is decided; don't attach a wet processor to the undifferentiated master mix if that makes menu/UI sounds echo.
- Resound EchoGate's useful policy is a *source eligibility* reference: effect enabled, valid active world target, not menu/UI or parked, not open area, reflection present, and measured echo energy/wet above threshold. This is to decide which sound gets OpenAL Soft Echo—not to call/use Resound's FMOD Echo DSP.
- Preserve the dry signal unchanged, add conservative OpenAL Echo wet, tame feedback, and clear/park delay state on UI/menu transitions so a menu click cannot ring out later. Adapt decisions/parameters to OpenAL EFX; no FMOD graph DSP nodes.
- Make OpenAL Soft processing actually reach the game audio in the existing SPZR bridge, and verify returned wet output/processed blocks; an attached FMOD bridge or configured AL slot alone is not proof. Keep dry fallback bounded and safe.
- Preserve top-level Occlusion Volume module/toggle (fixed preset: 35% direct loudness at full obstruction, clear path unchanged), independent Occlusion Lowpass, Reverb-first/Echo-second order, and uploaded `icon-2.png`.
- Do not bump/package as 0.1.4 until bridge sources/build are restored, host tests and Android arm64 build pass, package contents/icon/version are checked. Device audible verification still needs the user's game/device.

## 2026-11-04 continuation verification

- Fixed the newly added reflection-to-Echo acoustic regression fixture; strict host build now passes 22 acoustic checks (0 failures), 15 config checks (0 failures), and 10 Echo eligibility checks (0 failures).
- Vendored OpenAL Soft configured and built successfully as a static host library using CMake/Ninja; its initial parallel compile was OOM-killed, then succeeded with a single build job.
- New `tests/openal_soft_efx_effects_test.cpp` renders synthetic loopback audio through the actual SPZR backend and confirms audible (nonzero) wet output for both Reverb and Echo; test passes. `OpenAlSoftEfx.cpp` also passes strict standalone compilation.
- Cleanup was hardened for partially generated arrays by deleting every nonzero effect/slot/filter independently; generation validation now checks every ID.
- Critical remaining blockers: the bridge `.cpp` and source-aware processing path are still missing, and the single shared Echo effect/slot in the current EFX backend cannot represent independent per-source Echo parameters without source-indexed effect resources. No Android build, in-game menu/UI test, audible game verification, or package has been produced. Do not claim SPRM 1:1 parity or beta readiness.
