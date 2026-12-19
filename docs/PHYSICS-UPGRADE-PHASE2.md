# SPZR SoundPhysicz Physics Upgrade - Phase 2: Portal/Aperture + Material Spectra + Permeation

Phase 2 of the accuracy upgrade plan (`docs/PHYSICS-UPGRADE-PHASE1.md` covers air
absorption, room modes, and diffuse reflections). Targets: doorway/aperture
sizing for corner paths, measured material spectra shaping the 4-band reverb,
port-chamber distance cue, and the raised per-source permeation budget.
Verification is syntax-only (`g++ -fsyntax-only`); all tests written but not
executed, matching the project's standing "no local builds" rule.

## 1. Portal / aperture model (doorway sizing)

Corner-diffracted paths (RT-Audio `CornerSoundPath`) only exist when sound must
bend around a wall edge through an opening - but the path result never said how
**big** that opening is, so every corner path got the same dull 1.2 kHz floor.
Phase 2 measures the opening the path actually cleared through:

- New `CornerSoundPath::apertureCutoff` (normalized Hz/20 kHz, default
  `0.16f` = the historical floor, never overridden unless a path is found).
- The recorded bend radius in `findCornerSoundPath` is the distance from the
  ray's wall-hit point to the opening (1.25 = gap adjacent to the direct line,
  2.5 = sound swinging around a far corner). After a successful one-bend path:
  `apertureCutoff = 0.16 + 0.10 * (1.25 / distance)` (a gap right on the line
  opens up to 0.26 = 5.2 kHz; a distant swing stops at 0.21). Two-bend paths
  (sound through two staggered gaps) stay pinned at the 0.16 floor.
- Applied in `FmodSourceOcclusion.cpp` inside the existing `corner.found` +
  `modes.lowpassEnabled()` block, after the historical 0.16 floor and before
  the Phase 1 air-absorption `min`:
  `directCutoff = max(directCutoff, corner.apertureCutoff)`, then the ISO air
  `min`. Ordering: corner path max -> aperture max -> air min, and RT Audio off
  never constructs a corner path at all (RT-gated by construction).

## 2. Material spectra (measured roughness shapes the 4-band reverb)

Replaces the infeasible "8-band reverb": devices cap auxiliary sends at 6, and
bands 0-3 + echo + port chamber already use all six. The shaping therefore runs
**inside** the four existing reverb bands' input HF gains.

- `SppRoomMeasurement::diffuseFraction` (Phase 1 addition, now consumed):
  fraction of bounce surfaces that are material-diffuse, counted in the
  `findMaterialByBlockPos` lookup the probe already performs at every scatter
  site (zero extra queries). 0 when no bounce lands on a flagged surface -
  fail-closed to shipped voicing.
- BedrockRuntime publishes it only when `modernReverb && snap.spp.valid`,
  via the new 5th `publishRoomShape` parameter (`materialDarkening`);
  Legacy/RT-off publishes 0, which restores the shipped band HF gains exactly.
- `applyReverbShape(..., modeBoost, materialDarkening)` clamps dark to [0,1]
  and writes each band's `AL_EAXREVERB_GAINHF` as
  `bandHf * (1 - dark * kMaterialDarkWeight[i])` with weights
  `{0.0, 0.15, 0.35, 0.55}`: band 0 (early cluster input) stays flat, the
  late/cavern bands lose up to 55 % of their HF at full diffuse fraction -
  rough rooms sound darker exactly where the long tails live. `dark` joins
  the change-detection and `roomDark_` force-rewrite (`-1.0f` in
  `configureReverbBodies`/shutdown), mirroring `roomMode_`.

## 3. Port-chamber path cue (ISO air absorption, 6 kHz band)

The chamber's EAX delay was `distance / 343 m/s` but its HF gain was fixed.
`applyPortChamber` now writes `AL_EAXREVERB_GAINHF =
isoPathGainHf(portDistanceMetres)` (6 kHz band, 20 °C/50 % reference):
3 m = 0.98, 50 m = 0.70 (~3.1 dB), 100 m = 0.49, floor 0.45. Because hf is a
pure function of metres, the existing delay change-detection (0.002 s) covers
it; no extra publish path.

## 4. Permeation cast cap (8 -> 16)

`AcousticEvaluator.cpp` passes a probe limit of **16** instead of 8, so up to
16-block-thick terrain can complete a thickness estimate (the impl clamps at
32). The probe charges `casts` to the shared `SourceRayBudget` exactly as
before; a starved source is deferred whole and re-measured (fail-closed, no
stale occlusion). Worst-case charge doubles (8 -> 16 casts per blocked source,
once per snapshot) against the 400 room-cast ceiling - accepted. Wet
authorization, the `occlusion > 0` precondition, and "complete estimate only
increases obstruction" are unchanged. The probe-limit test bound follows
(`permeation_probe_test`: `+8` -> `+16`).

## Files touched

| File | Change |
| --- | --- |
| `src/spr/CornerSoundPath.hpp` | `apertureCutoff` field + bend-distance-based values |
| `src/audio/FmodSourceOcclusion.cpp` | aperture applied in the corner block |
| `include/spr/SppRoomMeasurement.hpp` | `diffuseFraction` (consumed this phase) |
| `include/spr/AirAbsorption.hpp` | `isoPathGainHf` (6 kHz port path) |
| `src/audio/OpenAlSoftEfx.{hpp,cpp}` | `applyReverbShape(..., materialDarkening)`, `kMaterialDarkWeight`, port `GAINHF`, `roomDark_` |
| `src/audio/FmodMasterEfxBridge.{hpp,cpp}` | 5th publish parameter, `g_roomDark` atom |
| `src/bedrock/BedrockRuntime.cpp` | `modernReverb` hoisted; publishes `darkening = modernReverb && spp.valid ? diffuseFraction : 0` |
| `src/spr/AcousticEvaluator.cpp` | permeation cap 8 -> 16 |
| `tests/corner_aperture_test.cpp` | new: 1-bend brightens to 0.26, 2-bend holds 0.16, sealed = default |
| `tests/permeation_probe_test.cpp` | bound `+8` -> `+16` |
| `tests/air_absorption_test.cpp` | `isoPathGainHf` asserts (50 m = 0.70 ±0.03, floor 0.45) |
| `tests/spp_diffuse_scatter_test.cpp` | `diffuseFraction` == 0 (specular) / 1.0 (diffuse) |
| `tests/CMakeLists.txt` | `corner_aperture_test` registered |

All touched sources and ~30 consumer test TUs pass `g++ -fsyntax-only`; test
bodies assert the hand-computed constants (ISO 6 kHz alpha re-derived from the
formula: 50 m = 3.09 dB -> 0.7007). Not pushed; awaiting device testing like
Phase 1.

## What this does NOT change

- Send count still capped at 6 (4 bands + echo + port chamber) - no 8th band.
- Port send gain formula and `portVisibility` (already exit-probability).
- Wet authorization, 400 room-cast ceiling, fail-closed conventions.
- Legacy/off publishing, the shipped band HF gains (`dark = 0` path).
