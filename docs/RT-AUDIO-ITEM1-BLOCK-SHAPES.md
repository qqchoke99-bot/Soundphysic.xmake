# RT Audio Item 1 — Bedrock block shapes and openings

Separate from the earlier M1–M5 milestones. Goal: use verified Bedrock collision
shapes for raycasts so openings and partial blocks are not assumed to be cubes,
without weakening per-source wet authorization or the 400-cast room ceiling.

## Current implementation

`BedrockBlockWorld` accepts an optional game-thread `ShapeFn` returning up to
8 local-voxel boxes. A valid empty shape is distinct from unknown; unknown,
malformed and oversized data fall back to the existing solidity callback.
The provider is cleared when the region, solidity callback or owning thread changes. No live Bedrock provider is
installed: this code does not currently provide real door state/shape support.
`partial_door_world_adapter_test` supplies a synthetic two-block door and tests
closed/open leaves, both heights, adjacent wall, invalid geometry fallback, and
wet authorization. Its result cannot validate real Bedrock semantics.

## Work needed to complete

1. Identify collision-query or clip entry points for each exact Android game
   build, including function ABI, memory lifetime, version/build gating, and
   loaded-chunk handling. The existing boolean solidity callback cannot distinguish
   unloaded cells from air, so its fallback alone does not prove safe unloaded-
   chunk behavior. Existing LeviLamina declarations are useful leads,
   not proof of compatibility with the supported Android binaries.
2. Integrate a verified, bounded game-thread adapter; never infer an empty
   shape from inaccessible, unloaded or failed world data. Avoid per-voxel
   unbounded allocation and verify shape coordinates and count.
3. Verify real doors, slabs, stairs and shape changes in a controlled world;
   check source wet authorization through closed walls and on world transitions.
4. Only enable on exact verified builds and fall back safely elsewhere. Preserve
   the room-cast ceiling and separately budget per-source shape/path queries.

The repository does not contain the game's runtime binaries needed for this ABI
verification. Do not redistribute proprietary Minecraft files in this project.

## 26.62-only investigation (current scope)

The user identified `qqchoke99-bot/super-winner` as the source of the Android
26.62 libraries. The supplied 26.62 `libminecraftpe.so` was inspected locally
outside the repository; it matches SHA-256
`4de40e1dcbbca6d4773af57fa6753afd991b95878bc5d51dcceaebf0d65283d8`.
The previously documented BlockSource address-point RVA `0x13d6e328` and
getBlock / solid-block slots 2 / 54 / 55 matched the binary. The generated
exported-symbol table did not identify a `fetchCollisionShapes`, `Block::clip`,
or voxel-shape function. Do not equate a generic vtable slot with any of those
functions based only on source declaration order.

`tools/audit_blocksource_2662.py` is a read-only, exact-hash-gated audit of
that vtable. It does not bundle the game binary, call game functions, or claim a
collision API has been identified. Follow-up is to identify a collision/clip
function and independently validate its 26.62 ABI and loaded-chunk semantics
before wiring the provider. No work on a 26.52 implementation is required for
this milestone.

The synthetic `shape_dda_differential_test` compares 10,000 deterministic rays
against a brute-force collection of partial AABBs, including negative positions
and both directions. This validates the adapter math only, not game ABI or chunk
availability.

### New static leads, not callable bindings

The generated LeviLamina **26.60.14** `IConstBlockSource` interface (not the
26.62 Android binary) places a chunk query, a position/radius chunk query and a
collision-shape vector overload at slots 15, 17 and 22 under the Itanium
vtable convention. Matching the known Android slots 2, 54 and 55 alone would
not establish these names. The following independent machine-code observations
make them useful investigation leads in the exact 26.62 binary:

* Slot 15, RVA `0x10370f50`, calls virtual offset `0x148` and tests its returned
  pointer before returning a boolean-like result.
* Slot 17, RVA `0x10371208`, reads x/z-like integers from its second argument,
  subtracts/adds the third argument, arithmetic-shifts by four, and iterates
  through pairs passed to virtual offset `0x78` (slot 15). This is consistent
  with, but does not prove, a chunk-region availability check. The fourth
  argument influences that check; client/server semantics are not established.
* Slot 22, RVA `0x1037767c`, copies a pointer from `[x1]` to `[x1+8]`, checks
  `x5`, and calls worker `0x10377734`. When `x5` is null it initializes three
  zero pointers on the stack, passes their address, and subsequently frees a
  non-null first pointer. The worker repeats the `[x5]` to `[x5+8]` operation,
  reads six floats through `x2`, and uses `w3` as a boolean-like flag. These
  observations fit a vector/AABB shape-collection wrapper but do not prove the
  element type, ABI, allocator compatibility, ownership or exact semantics.
  It appears to examine an area larger than the requested bounds; assigning
  returned boxes to an individual voxel would require special care.

`tools/audit_blocksource_2662.py --leads <library>` reproduces these observations
from the SHA-checked library. There is no runtime shape or chunk binding yet.
Further independent call-site analysis and device validation are needed before
any use; in particular, do not infer unloaded chunks are empty or copy a C++
vector across incompatible library runtimes.

A further indirect-call search found a **possible**, not yet type-proven,
slot-22 caller at `0x0fa51648` (call at `0x0fa51664`). It zero-initializes a
three-pointer object before passing it in `x1`, supplies a separate stack
object in `x2`, sets `w3=1`, passes a constructed object in `x4`, and sets
`x5` to null. After the call, it reads the first two pointers of the output,
iterates with a **24-byte stride**, loads floating-point fields and eventually
frees the first pointer. This strengthens the vector-of-six-floats hypothesis,
but `0xb0` is a common virtual offset across unrelated classes; it is not yet
proven that this caller's receiver is the audited BlockSource. The generated
26.60 declarations alone cannot prove that connection. Notably, the non-null
`x4` comes from an object constructor and must not be imitated by simply
inventing a pointer or C++ optional layout. The default-null case still needs
independent proof. The callsite was added to the read-only lead audit.

## Resolved binding (user-supplied `super-winner` libraries, 26.62)

The user supplied `qqchoke99-bot/super-winner` containing split archives of both
1.26.62 and 1.26.70 `libminecraftpe.so`. The 26.62 library again matches SHA-256
`4de40e1dcbbca6d4773af57fa6753afd991b95878bc5d51dcceaebf0d65283d8`, so the
earlier audit applies. The following chain was derived by disassembly and is now
wired as the experimental provider `copyBlockShape2662` in
`src/bedrock/BedrockRuntime.cpp` (fail-closed; no guessed slots):

* The slot-22 gatherer's worker calls the per-block collector shim at RVA
  `0x109f6524`, which loads `BlockLegacy` from `Block + 0x68` (the same audited
  field the identity reader uses) and tail-calls `BlockLegacy` vtable **slot 6**
  (`+0x30`) with register arguments `(legacy, block, region, position, aabb,
  outVector, ctx)`.
* `outVector` is a null-start libc++ vector of **24-byte world-space AABBs**
  `{min[3], max[3]}`; `push_back` at `0x1038bc28` grows it with
  `operator new` at `0x135d3f30` and frees the old buffer with the
  **operator-delete GOT stub at `0x135d3df0`** — the same stub the gatherer and
  the real caller at `0x0fa51648` use after their calls. The provider therefore
  starts the vector null (never stack-backed, so growth can never free stack
  memory), releases every non-null buffer with that audited stub, and never
  mixes this library's allocator with game-owned buffers.
* `getBlock` is the already production-verified slot-2 getter
  (`0x10371934`, runtime-checked against the live vtable by the identity
  path). It returns the state-specific `Block const&`, so door open/closed
  state reaches the collector. The collector clips to the query AABB; the
  provider passes the exact world-space voxel box and re-clips every returned
  box to the voxel through `clipWorldShapeBoxes`
  (`include/spr/BlockShapeBoxes.hpp`), which drops non-overlapping neighbour
  boxes, rejects non-finite/inverted input and rejects overflow past the
  8-box capacity — any rejection returns unknown and keeps the solid-cube
  fallback. Unloaded cells: `getBlock`'s null-chunk path returns no block, so
  the provider reports unknown exactly where the old fallback already applied.
* Gate: exact 1.26.62 update RVA (`0x09b7b338`), exact `getBlock` address, and
  the free-stub resolve; all reset on unhook. Disabled on every other build
  (26.60/26.70 keep the current fallback) until the same chain is re-derived
  for those binaries — the 26.70 library is in `super-winner` for that pass.
* Host test `block_shape_boxes_test` covers the clip math (full cube, edge
  slab, neighbour drop, boundary clip, verified empty, non-finite/inverted
  rejection, capacity overflow). Unbuilt and unexecuted locally; **device
  validation still required**: real doors (closed = muffle, open = thin-slab
  behavior), slabs/stairs, unloaded-chunk travel, world transitions, and
  raycast cost with the provider active (every visited cell now performs one
  `getBlock` + collector call; air cells allocate nothing).
