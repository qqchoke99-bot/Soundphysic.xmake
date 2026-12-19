# SPZR source handoff and unfinished work

This is a developer guide to the current source snapshot, not a claim that every feature works. Read it with `README.md`, `docs/RT-AUDIO-ITEMS-2-5.md`, `docs/RT-AUDIO-ITEM1-BLOCK-SHAPES.md`, and `research/BEDROCK_26_70_RE.md`. Where an older document says no build was performed, its statement refers to the investigation at the time; the Android build described below was subsequently completed.

## What this project is

Sound Physic Zero Remastered (SPZR) is an Android arm64 Bedrock native mod. It intercepts game/audio behavior, obtains world and listener data, estimates occlusion and room acoustics, and drives audio effects. The code combines project-specific SPZR work, existing SPP/SPR-inspired work, and third-party dependencies. See the license section before redistribution.

**Two separate editions:**

* **26.70 Experimental** replaces the old 26.52 Android workflow target. Build with `SPZR_NEWER_SUPPORT=ON` and `SPZR_TARGET_2670=ON`. The output is `libSPZR.so`. It has a specific static compatibility investigation and conservative runtime gates. It is not verified in-game. Do not enable it together with another SPZR edition.
* **Newer Support**, retained separately for 26.60/26.62, uses `SPZR_NEWER_SUPPORT=ON`, `SPZR_TARGET_2670=OFF`, producing `libSPZR_NewerSupport.so`. The historical `26.60+` label is not proof that every later Bedrock version is supported.

An Android CI build for both editions succeeded on commit `41701a460ff7d9a2eb93bee7a82d53a2ad31bf1b`: https://github.com/qqchoke99-bot/Soundphysic.xmake/actions/runs/49550903303 . This source snapshot contains the work from that build plus this handoff document. A successful build or host test does not prove device behavior. Never present a source ZIP as an installable mod.

## How the pieces connect

1. **Entry and lifecycle:** `src/ModMain.cpp` and `src/bedrock/BedrockRuntime.cpp` initialize the mod, hooks, runtime world and listener lifecycle. Start reading there. Game-version matching and safe failure are essential: never call a function just because an address looks plausible.
2. **Version-specific game interface:** `newer-support/BedrockNewerSupport.hpp`, `src/bedrock/SignatureResolver.cpp`, `src/bedrock/InlineHook.cpp`, and `src/bedrock/BedrockBlockWorld.*` resolve and access game data. Game memory and methods are ABI- and thread-sensitive. The 26.70 gate checks four observed RVAs; this is not a cryptographic identity check. Position discovery must succeed rather than use the old guessed offset.
3. **World sampling:** the current `BedrockBlockWorld` adapter and `include/spr/` world interfaces feed voxel/DDA-style queries to the acoustics code. A boolean solidity fallback is not verified collision geometry and does not establish correct behavior for unloaded chunks. Unknown or stale geometry must not silently become a safe opening.
4. **Acoustics:** `src/spr/AcousticEvaluator.*`, `include/spr/DirectionalRoomAnalysis.hpp`, `RoomAcousticController.hpp`, `SppRoomMeasurement.hpp`, and related headers calculate room and occlusion data. `src/spr/CornerSoundPath.hpp` and `SourceReflectionPaths.hpp` contain experimental source paths.
5. **Audio:** `src/audio/FmodSourceOcclusion.*`, `FmodMasterEfxBridge.*`, `OpenAlSoftEfx.*`, and `PushSourceRenderer.*` connect FMOD source state and DSP to OpenAL effects. Preserve thread ownership, callback lifetime, wet authorization and nonblocking real-time callbacks. Tests with synthetic worlds and loopback audio do not substitute for listening in-game.
6. **Presentation:** `src/launcher/LauncherMenu.cpp`, configuration files and version headers define launcher-facing settings and identity. The requested V2 Mod Menu UI is only for Ray Master; keep Reverb & Echo and Occlusion separate.
7. **Tests and evidence:** `tests/` contains host tests, `research/` contains version investigations, and `tools/audit_bedrock_2670.py` audits a separately supplied game binary. Do not redistribute proprietary Bedrock or FMOD binaries.

## Priority work to finish

### 1. Make 26.70 safe and verify it on a real device

* Confirm the exact game build matches `research/BEDROCK_26_70_RE.md`. Compare the library SHA-256 and build ID externally; the current runtime check uses observed signatures and RVAs and does **not** enforce the exact hash.
* Validate the actual client update hook signature/lifetime, region and local-player getters, BlockSource solidity thunk, and live LocalPlayer position decoding. Confirm behavior on entering/leaving worlds, loading screens, pause, reconnect, and shutdown. Failed validation must fail closed rather than invoke guessed addresses.
* Validate FMOD 2.03.15 DSP creation, callback/state ABI, threading, effect routing, source lifetime and unload/reload. The symbol and layout audits are static evidence only.
* Check sound output and logs in a world: menus and UI, near/far sources, walls, caves/tunnels, music discs, rapid toggles and movement. Listen on the target device, including the S24 FE speakers with Dolby Atmos if available. Record build, exact game version, steps, logs and outcome; do not call it stable without these checks.
* Add negative tests for different binary fingerprints and unsafe lifecycle paths. Expand checks only when backed by the actual binary and device evidence.

### 2. Finish RT Audio items 2–5 (partially addressed in code; device work remains)

* **Connected obstacle paths:** the bounded solver can try up to two bends, but is a sampled approximation. All legs of an accepted path are revalidated inside the same search, and searches now draw from the shared auxiliary reserve (`SourceRayBudget`). Coverage around corners/openings and sealed-wall/geometry-change behavior still need real-world verification. Do not authorize stale paths.
* **Source reflections:** source-to-surface-to-listener legs, material response and excess travel distance are measured as before; the `ReflectionMotionGuard` is now connected to `channelReflection()` with a world epoch bumped on region transitions (`FmodSourceOcclusion::notifyWorldChanged()`). Material identity and device output are still not verified. Keep SPR dominant; SPP room measurement is supplementary. Early-only per-source EFX has host coverage, not proven device output; shared room/late effects are not independent per-source late EFX.
* **Movement:** a revoked or budget-starved path now snaps the redirected position back to the true source instead of gliding through possibly-closed geometry; transitions toward a freshly verified bend still smooth. Moving sources/listeners and opening/closing geometry still need listening tests for pops, lag, and wet leaks.
* **Scheduling:** audibility-prioritized scheduling is implemented (`SourceScheduling`: never-evaluated → budget-deferred fairness boost → known useful openings → nearest first). All source-related casts now share one explicit ceiling (`SourceRayBudget`, 448 = 400 primary + 48 auxiliary); direct occlusion and legacy direction-evaluation casts are inside it. Room casts remain capped at **400** total; Basic 100, Directional 150, and High/Custom must respect their configured ceilings. A denied source is deferred whole and never publishes from a partial measurement.
* Preserve wet authorization, sealed-wall jukebox blocking, and the tunnel fix; avoid excessive small-tunnel reverb. Existing EFX tails may decay after inputs are gated, which is different from continuing to feed unauthorized wet audio.

New host tests `source_ray_budget_test` and `source_scheduling_test` pin the budget partitions and priority order; they were written alongside this change but not executed in the same session, and no device validation exists. See `docs/RT-AUDIO-ITEMS-2-5.md` for the implemented approximation, limitations and current budget.

### 3. Real block shapes and doors: paused, not finished

The user explicitly paused Item 1, which targets 26.62. Synthetic AABB helpers and tests exist, but no verified real Bedrock collision-shape callback is wired. Do not enable guessed vtable slots. `docs/RT-AUDIO-ITEM1-BLOCK-SHAPES.md` and `tools/audit_blocksource_2662.py` document leads, not a validated ABI. Resume only when requested; first establish type, lifetime, call signature, allocator, loaded-chunk semantics, and game-thread safety on the exact binary. Doors, partial blocks, unavailable chunks and world changes need real-world tests.

### 4. Original Java SPP/SPR runtime: unfinished

The requirement is to run the **original Java** SPP/SPR code through a Java runtime/compatibility setup, not to present a C++ algorithm translation as completion. The intended targets include Java 1.20.1/Forge, Android, Zalith Launcher 2 and LeviLauncher. Preserve two separate simultaneously playing effects, with SPR dominant and SPP supplementary.

`tools/java-bridge/`, `src/bedrock/JavaSnapshotProducer.hpp` and `include/spr/Java*` are scaffolding, not an integrated runtime. Establish a supported runtime and cross-process or in-process interface, original mod dependencies, lifecycle and licensing; do not assume an Android JavaVM is a desktop Forge JVM or that two apps can directly share one. Use bounded, authenticated/versioned communication as appropriate; explicitly represent unknown/unloaded/stale world data. Do not pass OpenAL handles across contexts/processes, block audio callbacks, or circumvent Android isolation. Prove no-audio lifecycle first, then world synchronization, then authorized audio. Read `docs/JAVA-RUNTIME-BRIDGE-INVESTIGATION.md` and `tools/java-bridge/README.md`; older entries are chronological, not evidence the integration works.

### 5. Settings, sound and regression requirements

* Occlusion presets: Default 20, High 32, editable Custom 1–32. Default and High are fixed presets; Custom values must persist and actually take effect. Preserve requested room maxima and active default reverb. *Status: implemented in `FeatureState`/`LauncherMenu` (clamps and persistence covered by `feature_state_test` and `ray_master_persistence_test`); exact suite status still needs a measured run on this checkout.*
* “Sound Rotation” means redirecting sound around geometry/corners/openings, not merely HRTF orientation. HRTF remains experimental and off by default unless separately validated. *Status: redirection lives under the RT Audio (Beta) toggle (corner + direction-eval redirects); HRTF defaults verified false in `FeatureState` and the launcher card. Both toggles ship off by default.*
* Preserve no wet leakage through sealed obstacles, music-disc/jukebox behavior, menu/pause/UI gating, and launcher setting persistence. Compare enabled/disabled combinations and source motion.
* Reverb type on the RT Audio (Beta) card: exactly two options — **Legacy Reverb** (baseline SPR room voicing: SPP probe off, zero extra casts, reflection-shape publication disabled = shipped behavior) and **Modern Reverb** (retained SPP room probe; its early/late visibility modulates send gain and acoustic size, and its measured arrivals drive the EAX early-reflection cluster and late delay). *Status: implemented end to end — `FeatureState::ReverbType` (default Legacy, clamped) → `RoomAcousticController::setSppProbeEnabled()` gate plus gated `sppGainMod`/size blend → `publishReflectionShape(...)` gate in `BedrockRuntime` (invalid measurement fails closed to baseline) → V2 dropdown schema with legacy 0/1 slider fallback and `rt-audio.settings` persistence in `LauncherMenu`; `feature_state_test` extended. Unbuilt and unexecuted.*
* Ray-traced audio video parity: Modern Reverb now traces **denser** (up to 64 Fibonacci paths × 3 bounces, bounded by the remaining 400-cast room budget), the **permeation** experiment (wall-thickness muffling, ≤ 8 casts, obstruction-only) is exposed on the per-source path under `rtAudio && Modern`, and an accessibility **sound visualization** (rays from audible sounds → dots sized by loudness, classed by sound name, own 96-cast budget, diag-log output) is on the RT Audio card behind a default-off toggle. *Status: implemented — see `docs/RT-AUDIO-VIDEO-PARITY.md`; on-screen dot rendering still needs a verified render hook. Unbuilt and unexecuted.*
* Physics upgrade Phase 1: three measured-physics additions under the RT Audio gate — **air absorption** on the per-channel direct path (ISO 9613-1:1993, equations (3)-(5) verified against the standard's Table 1 to <1 %; distance → 2-pole lowpass cutoff matched at 8 kHz, follows the Occlusion Lowpass toggle), **room modes** in small hard enclosures (`computeModeBoost` product of size/hardness/enclosure/tail → EAX `DECAY_LFRATIO` scaled toward `{1.15, 1.50, 1.75, 1.90}`; RT Audio off publishes 0 = shipped ratios exactly), and **diffuse reflection** for the material table's previously-unused `diffuse` flag (deterministic cosine-hemisphere scatter blended 0.85 into SPP bounces; stone stays byte-identical specular). The reverb tail was deliberately left alone: EAX `AIR_ABSORPTION_GAINHF` 0.994 already equals ISO ~5.5 kHz over the decay path, and replacing the artistic size-HF term with pure ISO would brighten caverns. *Status: implemented — see `docs/PHYSICS-UPGRADE-PHASE1.md`; tests `air_absorption_test`, `room_modes_test`, `spp_diffuse_scatter_test` written and registered, all 27 affected TUs pass `-fsyntax-only`. Unbuilt and unexecuted.*
* Physics upgrade Phase 2: **portal/aperture model** — RT-Audio corner paths now record how big the opening they clear through is (`CornerSoundPath::apertureCutoff`, bend distance 1.25→0.26 / 2.5→0.21, 2-bend pins the historical 0.16 floor; applied in `FmodSourceOcclusion` between the corner floor and the Phase 1 air `min`), **material spectra 4-band shaping** — the SPP probe's `diffuseFraction` (share of bounce surfaces with the material `diffuse` flag, free from the existing `acousticsAt` lookup) is published by BedrockRuntime under `modernReverb && spp.valid` and darkens each reverb band's input `GAINHF` by `dark × {0, 0.15, 0.35, 0.55}` (`kMaterialDarkWeight`, `roomDark_` force-rewrite like `roomMode_`; dark=0 restores shipped HF exactly — this replaces the infeasible 8-band reverb: the 6-send cap means 4 bands + echo + port chamber are already all six), **port-chamber distance cue** — the chamber effect's `GAINHF` now follows `isoPathGainHf(metres)` at 6 kHz (50 m = 0.70, floor 0.45, derived from the Phase 1 ISO α), and **permeation cap 8→16 casts** (`AcousticEvaluator` probe limit, still budget-charged and fail-closed; doubles worst-case charge once per blocked source per snapshot). *Status: implemented — see `docs/PHYSICS-UPGRADE-PHASE2.md`; tests `corner_aperture_test` (new), `permeation_probe_test` (+16 bound), `air_absorption_test` (isoPathGainHf), `spp_diffuse_scatter_test` (diffuseFraction 0/1) written and registered; all touched sources + ~30 consumer TUs pass `-fsyntax-only`. Unbuilt, unexecuted, unpushed — Phase 2 + Phase 1 await device testing.*
* Several historical host tests have failed: `spp_stage1_test` (ceiling hit/coverage/roof), `directional_room_controller_test` (doorway-entry speed), and earlier acoustic-balance/streaming-disc checks. Re-run, diagnose and fix rather than silently accepting or claiming the full suite passes. Exact current status must be measured on the target checkout.

### 6. LeviLauncher package for the earlier 26.62 milestone

This is a separate pending task: package the **earlier partly finished 26.62 milestone**, not the newer Items 1–5 work, using a valid `lip.toml` and the LeviLauncher publication process. The previously supplied ZIP matched commit `b7d574ce8def86d70a7249b4d897d87b99c9828c` but was source-only; earlier compiled artifact retrieval failed. Obtain/verify the matching compiled binary or rebuild that exact historical commit before producing an installable package. A manifest alone does not create a public listing; release/tag and licensing requirements must be checked. See https://levimc.org/tutorials/develop/publish-a-package/ . Do not publish or open a pull request unless the user explicitly asks.

Reference: **Volt 2.0** by vacuusvita (https://github.com/vacuusvita/Volt-2.0) is a native FPS optimizer for Minecraft Bedrock 1.26.60 on Android, loaded through LeviLauncher's preloader — the same injection channel SPZR uses. It is a useful cross-reference for this item and for any future render-hook work: every signature in its `include/bedrocktools/memory/Signatures.hpp` is resolved against the exact shipped `libminecraftpe.so` for one build only, nothing carries across builds, and 2.0 deliberately removed all renderer writes after the 2.4.x line injected a 1.26.52 `RenderChunk.material.bin` into the 1.26.60 renderer and corrupted the world. Its hookable surfaces (`queueRenderEntities`, `LeafBlock::getRenderLayer` vtable slots, `LevelRendererCamera::setupViewArea`, `LevelBuilder::scheduleChunkBuild`) and its `Volt-levipack` packaging (manifest + `libVolt.so` + icon + resources, imported by LeviLauncher from a CI run) mirror the discipline SPZR follows. It is **not** a drop-in: it hard-targets 1.26.60.04_RC3 while SPZR targets 26.70 (26.62 paused), so coexistence would need a Volt port to 26.70 and an on-device test. It does not draw SPZR's sound-visualization dots and never writes to the renderer.

## Build and test

Prerequisites: CMake >= 3.20, Ninja, Android NDK with CMake toolchain, and Python 3. The Android build uses the vendored OpenAL Soft tree. Set `ANDROID_NDK_HOME` to an installed NDK:

```sh
cmake -S . -B build-android-2670 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
  -DSPZR_BUILD_ANDROID_MOD=ON -DSPZR_NEWER_SUPPORT=ON \
  -DSPZR_TARGET_2670=ON -DSPZR_BUILD_TESTS=OFF
cmake --build build-android-2670 --target SPZR --parallel
```

The output is `build-android-2670/libSPZR.so`. For the separate 26.62 edition use a different build directory, retain `SPZR_NEWER_SUPPORT=ON`, and set `SPZR_TARGET_2670=OFF`; the output is `libSPZR_NewerSupport.so`. Refer to `.github/workflows/android-build-only.yml` for ELF verification, package creation, checksums, and the `scripts/package_levipack.py` arguments. Do not mix editions in one profile.

Host tests do not require the NDK:

```sh
cmake -S . -B build-host -G Ninja -DSPZR_BUILD_ANDROID_MOD=OFF \
  -DSPZR_BUILD_TESTS=ON -DSPZR_NEWER_SUPPORT=ON
cmake --build build-host --parallel
ctest --test-dir build-host --output-on-failure
```

Run focused tests while developing, then the full suite and investigate failures. Previously `newer_support_2660_test`, `corner_sound_path_test` and `source_reflection_paths_test` passed as host tests; that is not a full-suite result. Use the version-specific research audit with privately obtained binaries only; consult the script's `--help` and its hash checks. Never commit game binaries, build products, secrets, or downloaded proprietary assets.

## Working safely and handing changes back

1. Inspect `git status` before starting. Preserve unrelated changes and don't reset other contributors' work. Read the affected implementation and tests before editing.
2. Treat real game pointers, hooks, DSP callbacks, ray budgets and threading as correctness boundaries. Prefer small fail-closed changes with targeted synthetic and negative tests; then verify on the actual device.
3. Record exactly what was tested, failed, or remains unknown; distinguish static findings, host tests, Android compilation and live listening. Do not claim a feature is complete just because it compiles.
4. Create a source archive for a release from the exact source used to build it, without build artifacts or proprietary files. Include new docs and preserve attribution.
5. Use the project's current branch. The user has explicitly canceled PR requests; do not open one. Avoid unnecessary CI runs.

## Licenses and distribution

Follow `LICENSE`, `assets/LICENSE`, `assets/NOTICE`, `assets/SPP-LICENSE.txt` and each third-party license, including `vendor/openal-soft-full/COPYING`. The user's intent for SPZR-original work is MIT and GPL-3.0 together; this does not override inherited third-party licenses. Static OpenAL redistribution obligations need an actual compliance review (including corresponding-source/relinking obligations where applicable) before publication. This document is not legal advice. Never redistribute the supplied proprietary game or FMOD binaries without rights.
