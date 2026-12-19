# SPZR SoundPhysicz Physics Upgrade - Phase 3: UTD Edge Diffraction + Adaptive Ray Counts

Phase 3 of the accuracy upgrade plan (`PHYSICS-UPGRADE-PHASE1.md` = air
absorption, room modes, diffuse reflections; `PHYSICS-UPGRADE-PHASE2.md` =
corner aperture, material-spectra reverb, port-chamber HF, permeation cap).
Verification is syntax-only (`g++ -fsyntax-only`); tests written but not
executed, per the standing "no local builds" rule.

## 1. UTD edge diffraction (corner path level)

The corner path search always found *that* sound gets around an edge, but its
level was a hand-tuned constant: `0.30 * exp(-excess/12)` for one bend and
`0.20 * exp(-excess/12)` for two. Phase 3 replaces that with the Uniform
Theory of Diffraction's Fresnel transition function in the standard
engineering reduction (knife-edge-equivalent single edge, shadow side),
in the new `include/spr/WedgeDiffraction.hpp`:

```
x    = excess path / wavelength              (UTD transition argument)
B(x) = sqrt(pi/8)(1 - j) - C(sqrt x) + j S(sqrt x)     (Fresnel integrals)
F(x) = 2j sqrt(x) e^{jx} B(x)               (UTD transition function)
G(x) = |F(x)| / (2 sqrt(pi x)) = |B(x)| / sqrt(pi)     (shadow-side gain)
```

Properties (all asserted in `tests/wedge_diffraction_test.cpp`):

- **Canonical limits**: `G(0) = 1/2` exactly - a receiver on the edge hears
  half the free-space amplitude (the classic -6 dB knife-edge value); deep
  shadow decays with the Fresnel `1/sqrt(x)` law; `G <= 0.5` always.
- **Validation anchors** (independent of this code): `F(1) = 0.8095 + 0.2322j`
  matches the published UTD reference `0.81 + 0.23j` to three decimals, and
  `C(1) = 0.904524, S(1) = 0.310268` match the standard Fresnel table. The
  small-x asymptote `F(x) -> e^{j pi/4} sqrt(pi x)` reproduces `G(0) = 1/2`.
- **Frequency dependence**: at a fixed 0.5 m detour, gain falls from 0.370
  (100 Hz) to 0.262 (500 Hz) to 0.103 (5 kHz) - treble diffracts away first,
  which is why the treble side stays owned by `apertureCutoff` (Phase 2).
- **Reference frequency**: the broadband corner level is evaluated at
  `kCornerDiffractionReferenceHz = 500` (the perceptual "body" of a sound).
  A typical one-block detour (excess ~0.47 m) lands at `G ~ 0.267`, the same
  -11..-12 dB feel as the historical `0.30 * exp(...)` voicing, while a far
  swing (excess ~0.95 m) drops to ~0.21 and a deep two-corner detour to
  ~0.03 - real geometry dependence instead of a flat constant.
- **Two-bend cascade**: `cornerTransmission2(d1, d2)` multiplies one gain per
  edge, each measured against its own local virtual direct path
  (`d1 = |src->b1| + |b1->b2| - |src->b2|`, `d2 = |b1->b2| + |b2->lst| -
  |b1->lst|`).
- **Fail-closed**: negative excess, non-positive wavelength/frequency, or
  non-finite input returns 0 (a broken measurement can only make the corner
  path quieter, never louder).

Existing guards held when swapping the formula: the `corner_sound_path_test`
bounds (`< 0.3` one-bend, `< 0.20` two-bend) and the full-pipeline
`occlusion_and_doppler_test` bound (`cornerGain < 0.31`) all still hold with
margin (0.262 / 0.026 / 0.267 respectively - computed from the exact test
worlds).

## 2. Adaptive ray counts

Three layers now, all fail-closed and all result-preserving:

1. **Room pipeline** (already shipped, untouched): `AdaptiveRayBudget`
   hysteresis scales the basic/directional probe counts from observed room
   casts (level 0-2), bounded by the 400-cast ceiling.
2. **Corner search (Phase 3)**: `findCornerSoundPath` now ranks every
   candidate bend by its exact theoretical path length *before any cast*
   (pure arithmetic), tests cheapest-first, and stops as soon as the
   remaining candidates cannot beat the best clear path - branch & bound
   with each candidate's leg-1 length as the lower bound on any path through
   it (one- and two-bend alike). Because candidates are pre-sorted by exact
   length, the accepted path is the **globally shortest clear path -
   identical to the old exhaustive nested scan** - while the common
   adjacent-gap case terminates after a handful of casts instead of the full
   17-32 allowance. Pending bend-1s are re-checked against the current best
   before their sub-paths are probed (`leg1 >= bestLen` skips), and the
   budget-exhaustion semantics (`casts + 2 > maxCasts` returns the best
   found so far) are unchanged.
3. **Occlusion variation offsets (Phase 3)**: the eight offset centerline
   traces in `AcousticEvaluator` keep their original nested order but stop
   as soon as an offset proves a fully clear side path (`best <= 1e-6`) -
   occlusion is non-negative and the aperture branch only distinguishes
   `best <= 1e-6`, so the remaining offsets cannot change the result. Exact
  value, fewer casts.

Worst-case cast counts are unchanged (every budget bound is still checked
before each cast); only typical counts drop. `SourceRayBudget` allowances
and the 400-cast room ceiling are untouched.

## Files touched

| File | Change |
| --- | --- |
| `include/spr/WedgeDiffraction.hpp` | new: Fresnel integrals, `utdTransitionF`, `utdEdgeGain(At)`, `cornerTransmission(2)`, 500 Hz reference |
| `src/spr/CornerSoundPath.hpp` | branch-and-bound candidate search; UTD `transmission` replaces `0.30/0.20 * exp(...)` |
| `src/spr/AcousticEvaluator.cpp` | variation-offset early exit (`best <= 1e-6`) |
| `tests/wedge_diffraction_test.cpp` | new: F(1) anchor, G(0)=1/2, monotone envelope, frequency order, cascade, fail-closed guards, 0.47 m envelope |
| `tests/CMakeLists.txt` | `wedge_diffraction_test` registered |

25 affected TUs pass `g++ -fsyntax-only` (all touched sources + every test
including `AcousticEvaluator`/`CornerSoundPath`). Not pushed; Phase 1-3
await device testing together.

## What this does NOT change

- The path search itself (1-2 bends, ring radii, direction rotation, budget
  guards, `apertureCutoff` Phase 2 values) - only ordering/termination and
  the transmission formula.
- Wet authorization, the 400 room-cast ceiling, `SourceRayBudget` phase
  accounting, fail-closed conventions.
- Room-level `AdaptiveRayBudget`, SPP probe sizing, send counts (still 6).
