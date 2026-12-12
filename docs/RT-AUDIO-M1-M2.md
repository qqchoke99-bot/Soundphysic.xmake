# RT Audio Beta: M1 and M2

M1: source-specific reflected-path measurement. M2: keep early and late
reflection measurements distinct, supplementing the existing dominant room
reverb. M3–M5 cover partial blocks/openings, live materials and moving
sources. The user has now requested all five.

`src/spr/SourceReflectionPaths.hpp` is an isolated experimental native RT Audio
measurement, not original SPP or SPR Java code. It samples up to six source
rays and validates each return segment, honors a caller-provided cast budget,
and bins reflected paths by 50 ms excess arrival relative to direct sound. This
is an approximation, not specular path solving or wave simulation. RT Audio
now invokes it for diagnostic measurements only, using spare casts from its
existing shared 48-cast per-update corner budget (outside the 400 room-cast
ceiling). Diagnostics count samples and early/late returns. The per-source room send now uses a bounded attenuation-only adjustment based on
fresh material-weighted observations; late observations separately adjust the
existing echo send. It runs after per-source wet authorization and cannot raise
any send or establish an opening. This is not independent early/late EFX delay:
reverb and echo effects remain shared, and effect audibility is unverified. The current
Bedrock adapter treats solid voxels as cubes; a miss may not establish loaded
world geometry. Until verified availability and safe source authorization are
provided, missing or blocked data must not permit reflections through walls.

SPZR already has shared EAX early/late parameters and a separate echo path;
separate source-specific effect slots are not available by assumption (existing
sends are in use). A safe audible implementation needs independent processing or
resource arbitration, per-source wet gating, lifecycle handling and device
validation. The original Java bridge remains unfinished and is not replaced by
this RT Audio experiment. Synthetic tests are source-only, unrun. No build.

## M3–M5 status

M3: `VoxelShapeRay.hpp` has a portable box intersection but no verified live
Bedrock collision-shape callback; door shapes remain unimplemented. Existing
corner search is bounded and checks both legs but is only a voxel approximation.
M4: source diagnostic returns use existing per-hit material lookups; unknown
identities still use the existing fallback, not verified live material data.
M5: `ReflectionMotionGuard.hpp` provides an unconnected expiry/movement check;
there is no completed source-reflection cache or audible moving-source update.
These are partial implementations, not completed milestones. No build or tests.

The live mix adjustment is deliberately limited to reducing existing authorized
sends; missing, stale, or moved-source observations fall back to the prior room
mix. This experimental attenuation is not a port of SPP/SPR and needs real-device
listening before tuning. Real collision shapes and material identity remain
unverified; M3–M5 are not complete.
