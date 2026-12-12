# SPP-inspired experiments — work in progress

These local changes are unbuilt and untested. They do not constitute a complete
port of Sound Physics Perfected (SPP) or its enhanced reverb.

## Room measurement and reverb

**Update:** At the user's request, the active room controller no longer blends SPP-derived values into
SPR reverb. The C++ SPP room probe is currently not invoked by the active controller. The RT reflection-shape publication is
also disabled because it depended on that probe; other RT Audio paths remain.
The experimental implementation and tests below remain in the tree but are
not used to authorize or shape the active room reverb path. The original directional shelter cap
still applies, so this change alone may not fix the reported cave.

The following describes the retained experiment, not the current active path:

- The existing SPP-derived listener-centred probe is combined with SPZR's own
  room analysis. The fallback roof and enclosure evidence now scales by the
  number of directions actually sampled, including when directional analysis is
  invalid or non-finite. Finite directional measurements still take priority.
  Unavailable worlds and out-of-range listener positions are rejected before
  raycasting or converting positions to block coordinates.
- RT Audio Beta's early-reflection shape now receives the mean **full return
  path** of visible arrivals under 50 ms. Previously it received the mean
  outgoing path length across visible returns, including late ones. This is an
  estimate of listener-centred reflections, not a per-source propagation delay.
- With RT Audio on, the visible late-return mean also adjusts EAX late delay
  relative to early reflections; missing late data retains the baseline. Turning
  RT Audio off restores the original per-band late delay. This is a bounded
  approximation, not SPP's full modern reverb model.
  `spp_reflection_measurement_test` adds unrun synthetic checks for full-path
  distance, blocked returns, and the 50 ms early/late split.
- RT reflection updates now commit the changed EFX properties to the live slots;
  updates are deferred while reverb input is gated, to avoid reshaping a tail.
  `rt_reflection_slot_render_test` is an unrun loopback regression that compares
  early wet impulse energy at different delays. Lifecycle and device tests are
  still required.
- Default reverb is not replaced with SPP's enhanced-reverb implementation. The
  changes do not add a separate enhanced-reverb mode or tuning interface.

## Permeation experiment

`spr/PermeationProbe.hpp` estimates distance through solid voxels and an
absorption-weighted distance. An SPP-inspired power-law transmission estimate
can be calculated only for complete measurements. This is not identical to SPP:
it uses SPZR material coefficients rather than Java explosion resistance.
It is bounded and wired to the direct-occlusion evaluator behind an internal
`experimentalPermeation` flag that is false by default and not exposed in the
launcher. It does not open wet paths or change reverb permissions. Complete
measurements can only increase existing obstruction; incomplete ones leave it
unchanged. The opt-in adds at most eight casts per evaluated source. It approximates hit blocks as full
voxels; Bedrock collision shapes and Java explosion resistance are not exposed
by this experiment. An incomplete result must not be interpreted as a clear
path. Even a complete result is only as reliable as the adapter's raycast and
material data.

## Separate-layer foundation

`SppSeparateReverb.hpp` calculates a quiet independent SPP-inspired early/late
reflection proposal. It has no audio routing and does not change SPR outputs.
It does not claim to implement SPP's complete reverb or a separate SPP echo.
The existing renderer uses up to six OpenAL sends, including the RT port send;
separate reverb and echo need independent routing and a device-capability
fallback without bypassing source wet authorization. No separate layer is audible
yet. The unit test is unrun.

## Before enabling anything further

1. With permission, build and run the room, RT reflection, and permeation tests;
   investigate existing failures rather than treating this as a clean suite.
2. Add comparison cases for partial blocks, unavailable geometry, and thick
   walls. Validate Bedrock collision and material data on-device.
3. Before exposing or enabling permeation, validate direct and wet occlusion gates,
   add a shared per-update cast budget, and compare against the existing model.
4. Validate audible transitions, cave/room behavior, and the previously fixed
   jukebox wall leak on the target device before claiming a completed feature.

The SPP-derived room adapter retains the MIT attribution in
`assets/SPP-LICENSE.txt`; other project and third-party licenses still apply.
