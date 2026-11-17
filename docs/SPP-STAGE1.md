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

## Multi-mod / LeviLauncher pre-hooked entry fix in 0.1.9.0

1. **Already-hooked `ClientInstanceUpdate` entry recovery (`src/bedrock/Arm64Prologue.hpp`, `src/bedrock/SignatureResolver.cpp`, `src/bedrock/Arm64Reloc.hpp`, `src/bedrock/InlineHook.cpp`, `src/bedrock/BedrockRuntime.cpp`):**
   - Device logcat on 1.26.52 confirmed `ClientInstance::update` (`base + 0x98036a4`) already had its opening 16 bytes (`+0x00..+0x0F`) patched by a launcher/other-mod inline hook, leaving `+0x10..+0x1C` (`a90457f6 a9054ff4 910003fd d112c3ff` = `stp x22,x21,[sp,#0x40]; stp x20,x19,[sp,#0x50]; mov x29,sp; sub sp,sp,#0x4b0`) matched by anchor fallback (`0.1.8.9` failed closed cleanly instead of crashing mid-prologue).
   - `arm64::normalizeFunctionEntry()` now detects verified AArch64 function-head detour stubs (`LDR Xt,#8; BR|RET Xt; .quad dest` including GlossHook X18/JumpRet, `MOVZ/MOVK/BR`, `ADRP+ADD/LDR+BR`, GlossHook `Jump32`/`Jump128`, 20B aligned-literal jumps, and 4B near `B` stubs) and rewinds to the exact original function entry (`base + 0x98036a4`) while still rejecting any mid-prologue detour or orphan signed-offset SP store.
   - `hookWithExistingStub()` chains onto the recovered entry through `pl::memory::hook` / `pl_hook` (via `libpreloader.so` or `RTLD_DEFAULT`), with an architecturally atomic single-word `B` island fallback for verified 16-byte stubs, bounded `waitOriginalPtr()` spin protection across chain updates, and one-shot watcher latch on hard hook/entry refusal (eliminating repeated scans and log spam).

