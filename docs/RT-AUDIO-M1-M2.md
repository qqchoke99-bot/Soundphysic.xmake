# RT Audio Beta: M1 and M2

M1: source-specific reflected-path measurement. M2: keep early and late
reflection measurements distinct, supplementing the existing dominant room
reverb. M3–M5 cover partial blocks/openings, live materials and moving
sources. The user has now requested all five.

`src/spr/SourceReflectionPaths.hpp` is an isolated experimental native RT Audio
measurement, not original SPP or SPR Java code. It samples up to six source
rays and validates each return segment, honors a caller-provided cast budget,
and bins reflected paths by 50 ms excess arrival relative to direct sound. This
uses a mirrored-listener candidate on the sampled voxel face with both legs
checked. It approximates single-bounce specular paths; it is not wave simulation
or a complete path solver. RT Audio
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

M3: `BedrockBlockWorld` can consume an optional bounded verified shape callback,
with synthetic half-slab coverage and solid-cube fallback. No verified live
Bedrock shape callback exists yet, so real doors remain unimplemented. Existing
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

### Live shape research

LeviLamina's generated declarations at commit
`497c0cb1d21bfadb6d13aeff3028ed828fbea0f5` describe
`BlockSource::fetchCollisionShapes` and `Block::clip` APIs, as well as
`VoxelShapes::VoxelShape`. These declarations are useful leads, not evidence
that a matching exported symbol, vtable slot, parameter layout, return ABI, or
lifetime has been verified on either supported Android Bedrock binary. In
particular, the APIs include `std::vector`, `optional_ref` and other C++ types;
guessing their layout/calling convention would risk a crash. Until the exact
build is verified the optional shape callback stays unbound and M3 remains
unfinished. Sources:
https://github.com/LiteLDev/LeviLamina/blob/497c0cb1d21bfadb6d13aeff3028ed828fbea0f5/src/common/common/mc/world/level/BlockSource.h
https://github.com/LiteLDev/LeviLamina/blob/497c0cb1d21bfadb6d13aeff3028ed828fbea0f5/src/common/common/mc/world/level/block/Block.h

## Experimental source-specific early EFX

The per-source renderer now attempts a separate early-only EAX effect and slot
per eligible source, using source send index 2 when the context supports at
least three sends. Its delay comes from the measured excess path and its input
is limited by the already-authorized per-source room send. If allocation or
capability checks fail, it falls back to existing shared room/echo effects.
This is experimental, unverified on device, and does not provide a separate
per-source late-reverb engine. Real door shapes and reliable live material
identity remain outstanding. Existing effect tails may decay after input is gated.
