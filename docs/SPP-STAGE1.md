# SPRZ 0.1.8.7 — SPP stage 1 source candidate

Not an Android release. No device listening/crash testing or Android link performed.
Original 0.1.8.6 sources remain untouched.

## Preserved
FMOD/OpenAL EFX bridge architecture, existing source occlusion and Doppler paths, menu/features, dry audio route, original smoothing, original material fallback. Existing license/NOTICE files are retained, not relicensed.

## Bug fixes
- Read native StateVector position into a 12-byte float structure, not the 24-byte acoustic double vector.
- Restrict FMOD listener fallback to a present player and region, avoiding obvious teardown reuse.
- Publish zero new acoustic sends on invalid inputs or region transitions while update callbacks continue, and on evaluator failure.
- Clear cached acoustic state on bridge stop.
- Stop the audio fallback pump overwriting measured wet strength once the driver hook is installed.
- Use a 500ms elapsed-time room cadence instead of 30 update calls.
- Correct scanner anchor coverage at the end of a readable range.

## SPP-derived integration
Reference: supplied SoundPhysicsPerfected-Master, version 1.17.5, RaycastingHelper.java castBlueRay / calculateEnhancedReverb.
- Listener-centred deterministic paths: 12 paths, at most 3 surface hits each.
- Reflect direction about measured face normals; test hit-to-listener visibility.
- Separate early/late return visibility, shaping original SPR send bands by .75 + .25 * visibility.
- SPP-style mean visible-path-distance cubed volume estimate, adapted with cube-equivalent area and existing absorption. Blend 25% of derived decay with 75% original SPR decay.
- Five extended roof probes veto false short-range sky classification.
- Remains bounded, allocation-free in the new measurement, on the game thread.

This is NOT a faithful complete SPP port. Reflection classification explicitly uses seconds and the full return distance; it does not copy upstream's ticks-named speed/50ms ambiguity. Material identity, unique-surface accounting, sound relocation, propagation/permeation and Java threading are NOT ported. The 25% blend is our conservative integration policy, not an upstream SPP default. Extra casts add CPU work and require device profiling.

## Remaining limitations
- 256-block roof misses do not prove sky; any nearby overhang detected by a probe vetoes the outdoor gate and can retain effects outdoors under trees/overhangs. Native sky/dimension-aware queries remain future work.
- Audio-worker freshness gate now expires acoustic authorization after 2 seconds without publication. New sends stop, then a bounded tail window of 3 seconds and a ~200ms exponential fade silence the wet return. These timings require on-device tuning; long natural tails may be shortened.
- Existing material fallback treats solids alike; water detection remains unavailable.
- No runtime SPP toggle yet; compare against the untouched original build for A/B listening.
- Source changes to lifecycle and parameter ownership have syntax checks, not a simulated concurrent/device lifecycle test.
- Do not use prior slot-54 ABI advice without independent re-verification.

## Validation completed
Built and ran with g++ C++20 + AddressSanitizer/UndefinedBehaviorSanitizer:
- spp_stage1_test: float layout, enclosed room, bounded/deterministic returns, distant roof, outdoors, adapter teardown PASS.
- environment_raycast_test PASS.
- environment_probe_test PASS.
- bedrock_world_adapter_test: 8 checks, 0 failures.
- send_smoothing_test PASS.
- signature_resolver_gap_test: 9/9 PASS.
Host syntax-only compile of BedrockRuntime.cpp, SignatureResolver.cpp and FmodMasterEfxBridge.cpp PASS using the test logger shim. This does not verify Android/preloader ABI or final linking.
Full CMake/OpenAL-backed suite and Android build not run.

## Attribution
SPP: Copyright (c) 2025 RedLifeDev, MIT. Full notice: assets/SPP-LICENSE.txt.
The original project and dependency notices remain unchanged; this document makes no claim that all bundled code can be relicensed MIT.

## Default-silent gate revision
- EFX master wet blend initializes at zero; master sends are explicitly silenced at worker startup.
- Worker requires a fresh (under 2 seconds), evaluated measurement with finite sends and positive enabled effect energy before authorizing new input.
- Wet output fades in only after permission. On withdrawal, master sends are silenced; the wet return remains available for a bounded tail then fades to zero.
- Queues continue draining even with zero wet output. Dry FMOD audio remains the output in the unauthorized startup state.
- Echo-only mode now retains a return blend when reverb is disabled; reverb sends still obey their own toggle.
- This output gate covers the combined master/per-source return, but does not redesign per-source acoustic measurement.
- acoustic_permission_test passed with ASan/UBSan. All six previous test binaries rerun successfully; bridge syntax check passed. Full OpenAL render integration and Android build still pending.
- Separate horizontal/vertical sector analysis is NOT implemented in this revision. Existing sphere sampling plus the stage-1 roof heuristic remain. Do not treat this revision as completion of the directional-classification redesign.
