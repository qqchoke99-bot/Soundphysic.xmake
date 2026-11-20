# SPZR 0.1.8.8 — SPP Stage 1 + Directional Room Controller + EFX Permission Gate

Target: Minecraft Bedrock **1.26.52 / 26.52 Android arm64-v8a** (`preload-native` / LeviLauncher preloader).
Untouched upstream baselines `SPZR-EFX-0.1.8.6-beta-source.zip` and `SPZR-EFX-0.1.8.7-spp-stage1-gated-source.zip` are retained separately in `backups/`.

## Preserved architecture & licensing
- Original SPZR identity, launcher menu toggles, per-source FMOD occlusion (volume + lowpass), Doppler path, and the hybrid **FMOD master DSP -> OpenAL Soft EFX loopback** bridge are preserved.
- Existing `assets/LICENSE` and `assets/NOTICE` remain intact and unmodified; unrelated code is not relicensed.
- Sound Physics Perfected (`SoundPhysicsPerfected-Master` 1.17.5) Stage 1 adapter retains `Copyright (c) 2025 RedLifeDev` (MIT) in `assets/SPP-LICENSE.txt` (bundled in `.levipack` alongside `LICENSE` and `NOTICE`).

## Root-cause fixes in 0.1.8.8
1. **OpenAL EFX auxiliary-slot commit & 4-band cavern routing (`src/audio/OpenAlSoftEfx.{hpp,cpp}`)**:
   - `configureReverbBands()`, `applyReverbShape()`, and `alsource_setEcho()` now commit updated effect properties to their live `AL_EFFECTSLOT_EFFECT` slots (OpenAL Soft updates same-type effect slots in place without clearing running reverb tails). Previously slots stayed on OpenAL default `EAXREVERB`/`ECHO` regardless of measured room geometry.
   - `applyReverbShape()` preserves SPR's ascending early -> mid -> late -> cavern band decay/density hierarchy (`0.25x / 0.60x / 1.00x / 1.40x`) with epsilon suppression.
   - Echo slot commits only when `echoSendGain > 1e-5` and a parameter changed, leaving decaying tails undisturbed.
   - Late reverb send 3 combines SPR bands 2 and 3 so large caverns (> 48 m) drive the long reverb slot.
2. **Default-silent permission gate & pure-wet additive master mix (`src/audio/FmodMasterEfxBridge.{hpp,cpp}`, `include/spzr/AcousticPermission.hpp`)**:
   - Loopback engine initializes ready and warm (`ready != audible`) with all send gains at `0.0`, `outputPermission = 0.0`, and `AL_DIRECT_FILTER` muted so `alcRenderSamplesSOFT` emits exclusively wet EFX return while FMOD's live dry stream passes through at zero latency without delayed-block dry duplication or gain inflation.
   - New effect input requires a fresh (`< 2.0 s`), evaluated, finite world acoustic measurement with positive energy on an enabled effect.
   - Withdrawing permission (exiting to open terrain, world unload, null region, or stale `>= 2.0 s` measurement) silences incoming sends immediately, preserves already-generated tails across a bounded `3.0 s` window while outdoor dry sounds inject zero new reverb, and linearly fades wet output over `200 ms` to exact `0.0`.
   - Open-area echo-only spaces (cliffs, open-top canyons, `reverb=false/echo=true`) authorize discrete echo without requiring indoor reverb. Disabling a toggle silences its send immediately; disabling both silences output immediately.
   - `stop()` clears cached acoustics, room shape, rings, and permission gauges so restarted sessions inherit zero prior permission.
3. **Per-source renderer gating & filter isolation (`src/audio/PushSourceRenderer.{hpp,cpp}`)**:
   - Per-source channels now obey the bridge permission gate and reverb/echo toggles (draining queued blocks safely with zero send gain when gated).
   - Each tracked source allocates its own reverb and echo lowpass filters rather than attaching `AL_FILTER_NULL` or mutating the shared master echo filter, and `retire()` unqueues and deletes OpenAL resources cleanly.
4. **Android multi-VMA signature scanner (`src/bedrock/SignatureResolver.{hpp,cpp}`)**:
   - Intersects `dl_iterate_phdr` `PT_LOAD` segments against all readable (`perms[0] == 'r'`) `/proc/self/maps` VMAs regardless of pathname (covering `extractNativeLibs="false"` APK mappings such as `split_config.arm64_v8a.apk` and anonymous COW pages created by inline hooks), coalesces adjacent readable pages so cross-page patterns match, keeps unreadable `---p` guard holes isolated, and scans all readable sub-spans of each segment instead of stopping after the first 4 KiB VMA.
   - Preserves verified 1.26.52 AArch64 signatures and slots (`ClientInstanceUpdate`, `ClientInstance` slots 31/32, `Actor` StateVector `+0x208` 12-byte float layout, and `BlockSolid` pointer-to-integer forwarding thunk `0xfb93630` -> `BlockSource` vtable `#0x1b8`). Does **not** use the unsafe slot-54 fallback or 26.60+ offsets.
5. **Additive directional horizontal + vertical geometry & single room controller (`include/spr/DirectionalRoomAnalysis.hpp`, `include/spr/SppRoomMeasurement.hpp`, `include/spr/RoomAcousticController.hpp`, `src/bedrock/BedrockRuntime.{hpp,cpp}`)**:
   - Adds a deterministic, allocation-free 30-ray directional measurement alongside the original 24-ray SPR spherical probe, 16-ray SPR `AcousticEvaluator`, and 12-path SPP multi-bounce visibility model:
     - **Horizontal wall ring**: 8 level sectors to `96 m`, opposing wall pairs, minimum lateral span, corridor length, corridor aspect ratio, and wall-clear probe source offset.
     - **Upper-horizon ring**: 8 interleaved `+24 deg` sectors to `96 m`, distinguishing vertical cliff/wall faces from flat low porch roof undersides.
     - **Vertical upward dome**: 9 rays (zenith + `24 deg` and `42 deg` cones) to `128 m`, distinguishing real ceilings and inward-curving domes from sheer open-top canyon walls, and recording misses explicitly as `ceilingUnresolved` (unknown beyond 128 m, never claimed as proven skylight).
     - **Vertical downward cone**: 5 rays to `64 m` for floor clearance and drop-offs.
   - Replaces the prior 5x256 binary roof veto with aperture-weighted Sabine decay (open boundaries act as unit-absorption `alpha = 1.0` escape surfaces) and continuous `reverbAuthority`/`echoAuthority` grading across `open_void`, `open_field`, `cliff`, `shelter`, `canyon`, `tunnel`, `enclosed_room`, and `large_cavern` (including > 48 m underground and Nether caverns, End islands, dynamic block edits, and doorway/entrance walkthroughs).
   - `RoomAcousticController` is the sole owner of `environmentWet`, room shape, and sends on a `500 ms` steady-clock cadence; `pumpAudioWithoutHook()` attaches with `environmentWet = 0.0`.

## SPP Stage 1 attribution & honest limitations
- Derived from `SoundPhysicsPerfected-Master` 1.17.5 (`RaycastingHelper.java` listener-centred reflected paths, hit-to-listener early/late visibility split at 50 ms using full return travel at 343 m/s, and mean visible-path cube volume estimate). Copyright (c) 2025 RedLifeDev (MIT); see `assets/SPP-LICENSE.txt`.
- First-bounce SPP reach is extended to `96 m` (subsequent bounces `48 m`, capped at 12 primary paths x 3 bounces) and blended additively with original SPR Sabine and directional aperture-Sabine rather than replacing SPR.
- Remaining limitations:
  - Per-block material naming and native water/skylight queries are not yet wired into `BedrockBlockWorld`; on device, solid blocks currently share a balanced default reflectivity while geometry, enclosure, corridor aspect, aperture loss, and path lengths drive room differences.
  - Ceilings beyond `128 m` and walls beyond `96 m` are tracked as unresolved beyond range and graded from measured surfaces within range.
  - Real Android 1.26.52 in-game listening/crash confirmation is still required to fine-tune perceived wet/decay balance and UI gate timing.

## Validation run
- Full host CMake/Ninja + vendored OpenAL Soft (`ALC_SOFT_loopback`) + fake FMOD suite: **37/37 CTest targets PASS**, covering default-silent startup, bit-exact dry gain preservation, invalid/NaN rejection, OpenAL slot-commit late-tail scaling, cave exit input cutoff + unchanged audible tail during loud outdoor bursts + bounded 3 s tail + 200 ms linear fade to exact zero, 2 s freshness expiry, open-cliff discrete echo, reverb/echo toggles, UI menu bypass, per-source permission gating/retirement/cap, multi-VMA COW/guard signature clipping, and all directional room geometries/transitions/block-edits/dimensions.
- Game-thread budget benchmark (`directional_room_controller_test`): 118–232 ray segments, 1,157–16,102 voxel checks, ~15–110 us average host execution time per 500 ms update (2 Hz).
- AddressSanitizer + UndefinedBehaviorSanitizer (`-fsanitize=address,undefined -UNDEBUG`): PASS on directional room controller, SPP stage 1, acoustic permission, multi-VMA segment clip, signature gap, Bedrock world adapter, probe, raycast, send smoothing, live multi-threaded OpenAL gate lifecycle (`core` + `tail`), and per-source renderer (`wet` + `cap`).
- Android `arm64-v8a` NDK cross-compile & `.levipack` packaging verified via GitHub Actions workflow (`c++_static`, `-Wl,-z,max-page-size=16384`, `-Wl,--no-undefined`).

## Android 14 crash & stability fixes in 0.1.8.9

1. **Seccomp `SIGSYS` fix (`include/spzr/SafeRead.hpp`, `src/bedrock/BedrockRuntime.cpp`):** Removed `syscall(SYS_process_vm_readv, ...)` — blocked by Android 14 `untrusted_app` seccomp-BPF, which killed the process immediately on frame 1 of `onClientUpdate()` right after `ClientInstanceUpdate` attached for the first time in `0.1.8.8`. Replaced with a thread-local nonblocking POSIX `pipe2`/`write`/`read` probe supporting ARM64 TBI / Scudo `0xb4` tagged pointers and rejecting null, misaligned, `PROT_NONE`, and unmapped pages cleanly via `EFAULT` with zero signals.
2. **Hook chaining, ARMv9 BTI & zero-window trampoline publication (`src/bedrock/InlineHook.cpp`, `src/bedrock/Arm64Prologue.hpp`, `src/bedrock/Arm64Reloc.hpp`, `src/bedrock/BedrockRuntime.cpp`, `src/audio/FmodSourceTap.cpp`):**
   - Delegate Android detours to LeviLauncher's `pl::memory::hook`/`unhook` when present (chained multi-mod hooks + BTI/PAC-safe GlossHook), with hardened inline fallback scanning 4 MiB steps inside `±124 MiB` for BTI-exempt direct `B` returns, pre-publishing static trampoline pointers before live code patching, atomic reverse-order stub writes, and rejecting intra-window branch targets.
   - Ordered `ClientInstanceUpdate` variants from 7 -> 6 -> 5 store pairs and added `arm64::normalizeFunctionEntry()` to rewind over any leading `SUB SP`, SIMD `STP`, or `PACIASP` (while preserving leading `BTI c` landing pads) so a suffix match can never hook mid-prologue.
3. **Main-menu, world-exit & DSP hardening (`BedrockRuntime.cpp`, `BedrockBlockWorld.cpp`, `FmodSourceTap.cpp`, `FmodChannelTap.cpp`, `FmodSourceOcclusion.cpp`, `FmodMasterEfxBridge.cpp`, `Log.hpp`):**
   - Added `ClientInstanceGetLocalPlayer` signature with vtable slot 32 fallback; gated `getRegion` (slot 31) strictly on `player != nullptr` and per-channel occlusion/taps strictly on explicit 3D in-world channels; clean `FmodSourceOcclusion::stop()` on world exit.
   - Clamped `BedrockBlockWorld` raycast/solid queries to `Y in [-64, 320)`.
   - Fixed `FmodChannelTap` full-frame dry passthrough when FMOD block size exceeds 512 frames (e.g. 1024 on Android), guarded non-positive channel counts, made `FmodMasterEfxBridge::tick()` non-blocking on Android's game thread, and routed all `BedrockRuntime` diagnostics into `spzr-log.txt`.

## Multi-mod / LeviLauncher pre-hooked entry fix in 0.1.9.0 / 0.1.9.1

1. **Already-hooked `ClientInstanceUpdate` entry recovery (`src/bedrock/Arm64Prologue.hpp`, `src/bedrock/SignatureResolver.cpp`, `src/bedrock/Arm64Reloc.hpp`, `src/bedrock/InlineHook.cpp`, `src/bedrock/BedrockRuntime.cpp`):**
   - Device logcat on 1.26.52 confirmed `ClientInstance::update` (`base + 0x98036a4`) already had its opening 16 bytes (`+0x00..+0x0F`) patched by GlossHook (`prev=[58000052 d61f0240 aae8cff0 b4000073]` = `ldr x18,#8; br x18; .quad 0xb4000073aae8cff0` with Android 14 Scudo `0xb4` TBI top-byte tag), leaving `+0x10..+0x1C` (`a90457f6 a9054ff4 910003fd d112c3ff`) matched by anchor fallback.
   - `arm64::normalizeFunctionEntry()` detects verified AArch64 function-head detour stubs (including Android 14 Scudo `0xb4` TBI-tagged trampoline targets while still rejecting kernel `0xffff...` and invalid words) and rewinds to the exact original function entry (`base + 0x98036a4`).
   - `hookWithExistingStub()` chains onto the recovered entry through `pl::memory::hook` / `pl_hook` (via `libpreloader.so` or `RTLD_DEFAULT`), with an architecturally atomic single-word `B` island fallback for verified 16-byte stubs, bounded `waitOriginalPtr()` spin protection across chain updates, and one-shot watcher latch on hard hook/entry refusal (eliminating repeated scans and log spam).

## Acoustic precision, Reverb/Echo balance & zero-clipping upgrade in 0.1.9.2

1. **Forest, foliage & terrain false-echo elimination (`include/spr/DirectionalRoomAnalysis.hpp`, `src/bedrock/BedrockRuntime.cpp`):**
   - Added constant-cost structural surface filters (`classifyWallHit`, `classifyHorizonHit`, and multi-layer foliage-crown rejection on the overhead dome) so 1x1/2x2 tree trunks, floating leaf canopies under partial sky, low terrain mounds, stepped hills, wooded banks, village streets, and 1x1 open dig pits stay strictly echo-free and reverb-free even under solid-only block queries.
   - Restricted discrete Echo strictly to large enclosed caves/caverns, deep sheer-walled rock canyons (`>= 9 m` continuously backed solid cliffs), wide underground galleries, and tall sheer mountain cliffs; small rooms, houses, porches, and narrow 1x2/3x3 strip mines produce clean reverb with zero slapback echo.
2. **Reverb vs Echo loudness balance (`include/spr/RoomAcousticController.hpp`, `src/audio/OpenAlSoftEfx.{hpp,cpp}`, `src/audio/FmodMasterEfxBridge.cpp`):**
   - Raised `ALC_MAX_AUXILIARY_SENDS` to 5 so all 4 independent SPR EAX-Reverb bands plus the dedicated Echo slot run concurrently; added `configureLoopbackVoicing()` for warm, clearly audible indoor/tunnel/cave diffuse reverb over full-scale FMOD dry audio, removed quadratic `baseWet` attenuation, enriched cave modal density, and toned down Echo send (`<= 0.30`), feedback (`<= 0.28`), and HF brightness (`damping 0.55..0.90`) so Echo sits naturally beneath Reverb.
3. **Distortion & clipping elimination (`src/audio/FmodMasterEfxBridge.cpp`, `src/audio/OpenAlSoftEfx.cpp`):**
   - Upgraded loopback input streaming to `AL_FORMAT_STEREO_FLOAT32` (with int16 fallback), added delay smoothing + 18 ms active-echo delay hysteresis to prevent un-crossfaded tap-jump zippering, and added C1-continuous soft-knee limiting on input, pure-wet return, and active dry+wet output (`peak < 0.99`).
4. **Source occlusion recycling & stereo isolation (`src/audio/FmodSourceOcclusion.cpp`, `src/audio/FmodChannelTap.cpp`, `src/audio/FmodSourceTap.{hpp,cpp}`):**
   - Reaps finished one-shot FMOD channels via `ChannelControl::isPlaying`/`getPaused`, rate-limits slot-full notices, forwards live 3D channel coordinates from `set3DAttributes`, isolates L/R one-pole filter states, and uses FMOD's live software sample rate.

## Natural big-cave loudness, continuous high-density raycasting & menu tail fade in 0.1.9.3

1. **Passive big-cave reverb loudness control (`src/audio/OpenAlSoftEfx.cpp`, `include/spr/RoomAcousticController.hpp`, `src/audio/FmodMasterEfxBridge.cpp`):**
   - Recalibrated the 4 parallel EAX-Reverb bands + Echo slot for passive reverberant energy (`E_wet < E_dry`), added Sabine `T60` steady-state energy compensation and 4-band Euclidean send-power normalization so multi-second caverns preserve their full decay length without acting as a volume amplifier, and added a distortion-free sample-ramped RMS wet-level guard keeping sustained mega-cavern `dry + wet` loudness within `~+0.9 dB` of dry (`<= +1.6 dB` ceiling).
2. **High-density `>= 20`-ray-per-direction raycasting & seamless cave continuity (`include/spr/DirectionalRoomAnalysis.hpp`, `include/spr/EnvironmentRaycaster.hpp`, `include/spr/SppRoomMeasurement.hpp`, `include/spr/RoomAcousticController.hpp`, `src/spr/SoundPhysicsConfig.hpp`):**
   - Upgraded directional probes to `24` horizontal (15 deg), `20` upper-horizon (18 deg at `+24 deg`), `21` ceiling dome (`1 + 8 + 12`), and `21` floor dome (`1 + 8 + 12`), plus `32` Fibonacci-sphere base rays, `24 x 3` SPP reflection/visibility paths, `24 x 2` SPR 4-band paths, and `20` max occlusion rays (~`224..413` segments, ~`25..190 us` per 500 ms tick at 2 Hz), while retaining strict zero false echo/reverb across forests, hills, villages, and open pits.
   - Added single-step pass-through over 1x1 cave stalagmites/stalactites/pillars, stair-stepped voxel cave arch detection, multi-level stacked-cave deep-strata overburden detection, deep-backed jagged wall protrusion handling, 3D spherical enclosure cross-validation, proportional transitional multi-band floors, and smooth release across gradual steps so reverb never cuts or drops out at irregular cave ledges.
3. **Natural reverb fade on game menu open with strictly dry UI (`src/audio/FmodMasterEfxBridge.cpp`, `src/audio/FmodSourceTap.{hpp,cpp}`):**
   - Replaced instant wet-ring flush on UI activity with an input-only menu gate (zeroing incoming EFX buffer + muting sends from sample 0, held across pause/menu sessions via 3D-vs-UI sound tracking) combined with a smooth raised-cosine pre-menu tail release so already-ringing world reverb fades away naturally while menu/UI sounds themselves receive zero EFX.
4. **One-shot channel adoption & clean occlusion lifecycle (`src/audio/FmodSourceTap.{hpp,cpp}`, `src/audio/FmodSourceOcclusion.cpp`, `src/bedrock/BedrockRuntime.cpp`):**
   - Added `consumePendingChannel()`, reset provisional slots before releasing rejected DSPs, suppressed benign `FMOD_ERR_CHANNEL_STOLEN`/`FMOD_ERR_INVALID_HANDLE` one-shot warnings, and preserved session `evaluatedSources` counts across `stop()`.

## Full all-mode Occlusion & 3D Doppler Effect in 0.1.9.4

1. **All occlusion modes independent, combinable, and sample-zero accurate (`src/spr/AcousticEvaluator.{hpp,cpp}`, `src/audio/FmodSourceOcclusion.{hpp,cpp}`, `src/audio/FmodSourceTap.{hpp,cpp}`, `src/bedrock/BedrockRuntime.cpp`):**
   - Wired all eight combinations of `Occlusion` (`spzr.occlusion`), `Sound Occlusion`, `Occlusion Lowpass`, and standalone `Occlusion Volume` (`spzr.occlusion_volume`) through `AcousticEvaluator::evaluateDirectOcclusion` with zero wasted environment-bounce raycasts and 1-ray clear-sightline fast exit.
   - Replaced the dry-leaking single-pole blend and inverted ramp math with a true cascaded 2-pole (`-12 dB/oct`, critically damped) matched low-pass filter across up to 8 speaker channels (mono/stereo/5.1/7.1), zero-pop first-block target snap, and click-free per-sample transitions while keeping unobstructed 3D sounds bit-exact dry and 2D/UI/menu sounds completely unattached.
   - Fixed negative-axis voxel face ping-ponging across multi-block walls so 1, 2, 3, and 5+ walls attenuate gain and cutoff monotonically; fixed double-added `+1.62 m` eye height (`StateVectorComponent::mPos` in Bedrock 1.26.52 already carries standing eye height, refined by co-located first-person FMOD camera height for sneaking/swimming/crawling while ignoring third-person camera offsets); expanded source tracking to 48 slots with a 64-entry lock-free pending-channel ring, immediate paused `playSound` attachment while armed in-world, immediate first-frame occlusion evaluation, and instant Mod Menu toggle updates.
2. **Physical 3D Doppler Effect (`src/audio/DopplerMath.hpp`, `src/audio/FmodSourceOcclusion.{hpp,cpp}`, `src/bedrock/FeatureState.hpp`, `src/launcher/LauncherMenu.cpp`, `src/bedrock/BedrockRuntime.cpp`):**
   - Implemented smoothed radial-velocity acoustic Doppler shifting (`f'/f0 = (c + k * v_{L,r}) / (c + k * v_{S,r})`, `c = 343 m/s`, bounded to `[0.65, 1.50]`) driven by `FMOD::ChannelControl::setPitch`/`getPitch` (with a zero-allocation dual-grain raised-cosine DSP fallback), preserving Minecraft's per-sound random base pitch and dynamic looping pitch updates (minecarts/elytra) and restoring exact base pitch on toggle-off or detach.
   - Added a sliding-window + EMA `VelocityTracker` covering both explicit FMOD velocities and finite-difference source/listener movement over 20 Hz game ticks, with teleport rejection, idle source decay, closest-approach softening, a capsule self-sound guard (keeping the player's own footsteps and hand actions at exact unity pitch), and complete 2D/UI/menu exclusion.

## 30-second Reverb Decay Ceiling, Richer Late Reverb Tail & Clearer Echo in 0.1.9.5

1. **End-to-end 30.0 s maximum reverb decay time (`vendor/openal-soft-full/include/AL/efx.h`, `vendor/openal-soft-full/alc/effects/reverb.cpp`, `vendor/openal-soft-full/al/eax/api.h`, `include/spr/{EnvironmentProbe,SppRoomMeasurement,DirectionalRoomAnalysis,RoomAcousticController}.hpp`, `src/audio/{OpenAlSoftEfx,FmodMasterEfxBridge}.cpp`, `include/spzr/AcousticPermission.hpp`):**
   - Extended `AL_EAXREVERB_MAX_DECAY_TIME`, `AL_REVERB_MAX_DECAY_TIME`, and OpenAL Soft's internal FDN `MaxDecayTime` (plus LF/HF shelf decay limits) from `20.0 s` to `30.0 s` (an uncapped infinite FDN drives feedback poles `a -> 1` and `DensityGain -> 0`, whereas `30.0 s` keeps every FDN line strictly passive with `a <= 0.9906`, zero extra RAM, and exact `-2.0 dB/s` Sabine decay).
   - Unified `kMaxReverbDecaySeconds = 30.0f` across `EnvironmentProbe`, `SppRoomMeasurement` (was `12 s`), `DirectionalRoomAnalysis` (was `20 s`), `RoomAcousticController` (was `14 s` / `20 s`, plus deep-rock subterranean absorption scaling so massive natural Bedrock caverns reach full `24..30 s` decay while cozy 1-block houses stay `~0.6..1.1 s`), `OpenAlSoftEfx::applyReverbShape` (`kDecayMax = {6, 15, 30, 30}` s), `FmodMasterEfxBridge::publishRoomShape`, and live cave-exit tail hold in `AcousticPermission` (preserving up to `30 s` decaying cavern tails when stepping outdoors while keeping stale/world-exit fail-close strictly bounded to `3.0 s + 200 ms`).
2. **Richer, clearly audible late reverb decay tails (`src/audio/OpenAlSoftEfx.cpp`, `include/spr/RoomAcousticController.hpp`, `src/audio/FmodMasterEfxBridge.cpp`):**
   - Raised loopback `AL_EAXREVERB_LATE_REVERB_GAIN`, decay HF/LF ratios, long-band `DensityGain` compensation, and late-band `sendGain[2..3]` weighting (~`+7.5..+8.4 dB` stronger late cavern decay tail) while trimming close early-reflection slap so integrated wet energy stays strictly passive (`E_wet / E_dry < 1.0`), steady-state mega-cave mix rise stays around `+1.0 dB`, peaks remain strictly `< 0.99`, and pause-menu tails decay monotonically with dry UI.
3. **Slightly louder, more noticeable discrete Echo (`src/audio/OpenAlSoftEfx.cpp`, `include/spr/RoomAcousticController.hpp`):**
   - Gently boosted loopback `echoSlot_` gain (`0.72 -> 0.85`), geometric/SPR echo send ceilings, cave echo balance, and echo clarity/feedback (~`+3.5..+5.5 dB` overall) so cliff, canyon, underground gallery, and distant cave-wall echoes are easy to notice while remaining cleanly below diffuse cave reverb, decaying without flutter, and keeping zero false outdoor/forest/house echo.

## Persistent Streaming Music-Disc EFX Across Repeated Occlusion Toggles in 0.1.9.6

1. **Zero orphaned streaming 3D channels across unlimited Occlusion/Doppler toggle cycles (`src/bedrock/BedrockRuntime.{hpp,cpp}`, `src/audio/FmodSourceOcclusion.cpp`, `src/audio/FmodChannelTap.{hpp,cpp}`):**
   - Kept in-world per-source 3D tracking armed across toggle cycles so disabling `Occlusion`, `Occlusion Volume`, `Sound Occlusion`, `Occlusion Lowpass`, and/or `Doppler Effect` glides attached streams (Jukebox music discs, portals, waterfalls, minecarts) to bit-exact unity dry passthrough without detaching or clearing their live FMOD channels or 3D positions; full DSP teardown runs strictly on world exit / menu entry.
   - Added `FmodChannelTap::forEachActiveChannel` plus live `FMOD::ChannelControl::get3DAttributes` hydration inside `FmodSourceOcclusion::adoptChannel` so already-playing explicit-3D streams re-adopt and evaluate immediately without needing to replay the sound.
2. **Uninterrupted Reverb & Echo recovery on streaming 3D sources with strict zero menu EFX preserved (`src/audio/FmodChannelTap.{hpp,cpp}`, `src/audio/FmodMasterEfxBridge.cpp`, `src/audio/FmodSourceTap.{hpp,cpp}`):**
   - Recorded audible output timestamps (`lastActiveAudioNs`) exclusively inside explicit-3D `FmodChannelTap::readCallback` and allowed `isMenuInputGated` to reopen after a full `>= 750 ms` dry post-UI guard when an unpaused 3D world stream continues past a UI toggle click or game resume — restoring full Reverb and Echo to still-playing music discs without replaying `playSound`, while keeping Main Menu, Pause/Settings menus, paused singleplayer discs, UI clicks/sliders, and 2D menu/background music 100% dry with smooth pre-menu tail decay.


## Newer Support (1.26.60 / 1.26.62+) frame-hook fix in 0.1.9.8

`SPZR Newer Support 0.1.9.6-mc26.60+` installed its `ClientInstanceUpdate` hook at
`0x09b6ed98` (1.26.60) / `0x09b6ee58` (1.26.62). That address is a **dead non-virtual UI
screen callback**, not the frame driver, so on device the FMOD tap attached
(`playSoundCalls = 79`) while `gameUpdateFrames` stayed `0` and no acoustics ever ran.

`0.1.9.9-mc26.60+` retargets the hook to **slot 24 (`+0xC0`) of the RTTI primary
`_ZTV14ClientInstance`**, `virtual bool ClientInstance::update(bool isInitFinished,
bool allowGameUpdate)` — `0x09b7b278` on 1.26.60, `0x09b7b338` on 1.26.62, dual-verified
byte-identical in both. Concretely:

1. **Correct ABI.** The detour is now `std::uint64_t (*)(void*, std::uint64_t,
   std::uint64_t, std::uint64_t, std::uint64_t)` and forwards `(x0, x1, x2)` while
   returning the untouched 64-bit `x0`, so `allowGameUpdate` (`w2`) and the `bool`
   result (`w0`) survive.
2. **Three independent resolution paths**, all targeting the same slot: the 6-variant
   `hits == 1` signature table, the structural anchor (split SP `>= 0x200` +
   `mrs tpidr_el0` + `{w2, w1, x0}` saves + `ldr xN,[x0]`, rejecting sret `x8`,
   `x3`/`w3` and 64-bit `x1`/`x2`), and a read-only RTTI
   `_ZTS14ClientInstance → _ZTI → _ZTV + 16` vtable resolver anchored six slots before
   `getRegion()`. The vtable verdict cross-checks the pattern, and a future slot shift
   is tracked automatically.
3. **Detour-chaining.** `detectDetourStubAtEntry()` recognises 4/8/12/16/20 B stubs at
   `+0x00`, and `normalizeFunctionEntry()` now rewinds the 20 B case where the
   `str d8` frame opener has been displaced (a "0-frame" prologue), so SPZR chains onto
   an existing mod/launcher hook instead of failing closed.
4. **Wrong-edition guard.** The install path computes the hooked RVA and refuses to keep
   a hook that lands on `0x09b6ed98`/`0x09b6ee58` (any stale 0.1.9.6-style build),
   logging the runtime library path and parsed Bedrock version alongside.
5. **Namespace-safe FMOD lookup (`src/audio/FmodLookup.hpp`).** `RTLD_NOLOAD` on the
   bare soname is no longer the only path: it falls back to a full-path `dlopen` from
   `dl_iterate_phdr` and then to a read-only in-memory ELF `PT_DYNAMIC` (`DT_GNU_HASH` /
   `DT_HASH`) export walk, which is what 1.26.70+'s `nativeLoadMinecraftRuntime`
   namespace split will require. Host tests cover the cascade, including refusing
   `STT_GNU_IFUNC` and non-executable symbol addresses.
6. **Logcat mirroring.** Diagnostic lines are now written to logcat as well as
   `spzr-log.txt` (previously a complete file could exist with nothing in logcat), and
   the tap teardown note no longer claims "(no attempt recorded)" when the tap simply
   succeeded earlier and was detached by teardown.

## 0.1.9.9: acoustic smoothness, entry latency, rim density, echo audibility

Four changes, each with a measurement behind it and a regression test that fails on the
previous behaviour.

### 1. Occlusion smoothing is now on the mixer, not the game thread

`FmodSourceOcclusion` ramped between two unsmoothed targets over a single DSP block
(~10.7 ms). The 20 Hz publish feeds it a raycast that is binary per wall, so one door
frame, slab, stair, or leaf edge entering the sightline produced a full-depth step inside
one block. Worst block-to-block envelope movement went from **98.7% of the full swing to
29.5%** (asymmetric slew: 75 ms close, 115 ms open, 95 ms shelf; a fully clear line of
sight converges in 30 ms, teleports still snap). `fmod_source_occlusion_test` now drives
the 20 Hz publish rate and asserts the bound, and fails if the slew is removed.

### 2. Entering a room no longer fades in from zero

The wet envelope faded in from exact zero with a 0.42 s rise (0.30 s per send band) even
when the geometry had already authorised the room one step inside the door. Measured on a
15x15 house at 4.317 m/s: **6.1 steps to 90% of the indoor level before, 2.2 steps after**.
Two causes, both fixed: the crossfade ran from silence regardless of state, and a
whisper-level pre-authorisation in the door jamb (wet ~0.012) put the real rise back on the
slow path. Falls keep their long constants - a real tail does take its T60 to decay.
`directional_room_controller_test` asserts <= 1.8 m and fails at 3.67 m without the fix.

### 3. Upper-horizon rim ring 20 -> 24 rays

Now 15 deg spacing, the same angular density as the level wall ring it is cross-referenced
against (it was coarser, so a 2-block cave arch could fall between two rim rays while both
neighbouring level rays saw wall). Purely a robustness/consistency change: measured T60
moved by <= 0.02 s in every hut, house, hall, cavern, canyon, tunnel and forest case.

### 4. Echo: unmasked where it can be perceived, not just made louder

Reported as "sometimes echo=true but I could not hear any echo". Two distinct facts:

* `echo=false` is correct most of the time. Echo authorises only for large enclosed
  caverns, opposing sheer cliffs, wide galleries and tall cliff faces; houses, forests,
  villages and open fields are strictly zero by design (that rule is what stops every tree
  echoing).
* `echo=true` and inaudible was real. OpenAL's Echo effect caps its tap at
  `AL_ECHO_MAX_DELAY = 0.207 s`, so a cavern with a 0.7-1.6 s tail masks a 0.2 s repeat no
  matter what the send gain is. The cavern trim therefore now raises echo only in spaces
  whose T60 <= 0.6 s, where the tap does land outside the tail; long-tail spaces keep the
  original conservative trim instead of being made louder and muddier.
