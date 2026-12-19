# Room and world geometry watchdog — in progress

The Bedrock adapter currently receives a boolean solid-block query and an optional,
experimental block identity callback. Its DDA raycast treats a reported solid voxel
as a full cube. No verified door-state or collision-shape callback was found in the
current adapter. A real open or closed door cannot yet be assumed to behave like
the synthetic full-voxel door in `world_geometry_watchdog_test`.

Added unrun regressions:
- a 5x5x5 air-volume stone room against the same wool room;
- an open pavilion with a thick stone roof, guarding against cavern classification;
- a simulated full-voxel doorway changing closed/open/closed across cache frames,
  plus adjacent wall, zero wet-gain and world-availability checks.

These checks exercise only existing SPR sends, not the unfinished separate SPP
layer. A zero-gain wet-send unit check is not a full per-source rendered-audio or
sealed-jukebox test. Add end-to-end source authorization, partial shapes and actual
Bedrock door-state tests once a version-verified game API is available. Do not
interpret an unavailable-world ray miss as a confirmed clear path.

The desired future pipeline keeps the spherical and directional probes primary,
uses SPP reflection measurements as supporting evidence without overriding safety,
and uses chord estimates when RT Audio is enabled. Investigate Bedrock APIs before
claiming game-provided room measurements or partial collision geometry. Stay within
the 400 room-cast guard, preserve per-source wet authorization, and test outdoor
false positives, invalid inputs, door edits and bounded work before enabling new paths.

`VoxelShapeRay.hpp` is a standalone segment/box geometry prototype, with a
synthetic partial-door test. It is not wired to the live adapter; a reliable
shape provider, multi-box selection, inside-origin handling, cache invalidation
and end-to-end occlusion tests remain prerequisites.

The previously proposed C++ SPP-derived helper measurement is not active in the
room controller. The requested direction is original Java code; that bridge is
not operational yet. Missing measurements are not a clear-path assertion.
