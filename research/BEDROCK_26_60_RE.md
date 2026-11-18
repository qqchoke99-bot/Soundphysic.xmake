# Minecraft Bedrock 1.26.60 (`26.60`) Android `arm64-v8a` Reverse-Engineering Report

Static ELF64 / `R_AARCH64_RELATIVE` / AArch64 disassembly audit of the Minecraft Bedrock `1.26.60` Android `arm64-v8a` runtime binaries (performed via `tools/re_bedrock_arm64.py`) for the standalone **SPZR Newer Support (`0.1.9.8-mc26.60+`)** edition.

## 1. Audited Binaries

| Library | Size (bytes) | SHA-256 | Toolchain / Notes |
| --- | ---: | --- | --- |
| `libminecraftpe.so` | `342,231,392` | `4e7f97ecf1989edfaa7ca4805acc907a63bd4c56f1b1965079b2c47f63e3a7c4` | Android NDK Clang/LLD `19.0.1`, 16 KiB aligned, RTTI present (`R_AARCH64_RELATIVE`), `PT_LOAD[0]` R+X `0x0..0x136869b0`, `PT_LOAD[1]` RW `0x1368a9b0..0x14006010` |
| `libfmod.so` | `1,179,776` | `cccad0a7e5cd5c975bb40979c418a66ca8448536549ff5ca352826180c605a6e` | GNU Build ID `4b8a6d0f35523701689a1db408d649a9`, 16 KiB aligned, FMOD Studio/Core 2.02 (DSP SDK `110`) |

> ## RETRACTION (0.1.9.8) — Break #1 below was WRONG
>
> This report originally identified `0x09b6ed98` as
> `ClientInstance::update(bool)`. It is **not**. `0x09b6ed98` is a non-virtual
> UI/screen callback: it has **no** primary-vtable slot, and nothing ever calls it
> from the frame loop. Newer Support `0.1.9.6` hooked it, so the FMOD tap attached
> but `gameUpdateFrames` stayed at `0` and no acoustics ever ran.
>
> Confirmed on a real 1.26.62 device session: base `0x78d376e000`,
> `getRegion` = `0x09b7f63c`, `getLocalPlayer` = `0x09b7f6d0` (both resolved
> correctly), hooked address `0x78dd2dce58` = `base + 0x09b6ee58` — exactly the
> dead callback, with `gameUpdateFrames = 0`.
>
> The real target is **slot 24 (`+0xC0`) of the RTTI primary
> `_ZTV14ClientInstance`**, `virtual bool ClientInstance::update(bool
> isInitFinished, bool allowGameUpdate)`:
>
> | Build | Primary vtable (`+16`) | Slot 24 RVA |
> | --- | --- | --- |
> | `1.26.60` | `0x1388fe70` | `0x09b7b278` |
> | `1.26.62` | `0x138904b0` | `0x09b7b338` |
>
> Its 72-byte head is byte-identical on both builds and is reproduced in
> `newer-support/BedrockNewerSupport.hpp`. All `0.1.9.8` resolution paths
> (signature, anchor, RTTI vtable) target that slot. See
> `research/BEDROCK_26_62_RE.md` for the dual-binary proof.

## 2. FMOD Core ABI Verification (100% Compatible)

- All **18 / 18** FMOD C++ symbols dynamically resolved by `FmodMasterEfxBridge`, `FmodSourceOcclusion`, `FmodSourceTap`, and `FmodChannelTap` are exported verbatim by `1.26.60` `libfmod.so`.
- All **6 / 6** FMOD symbols imported by `libminecraftpe.so` and tapped by SPZR are present among its 59 FMOD PLT imports.
- `sizeof(FMOD_DSP_DESCRIPTION) == 216` and `pluginsdkversion == 110` are byte-identical to `1.26.52`.

## 3. Primary RTTI Vtables in `1.26.60` `libminecraftpe.so`

| Class | Primary Vtable Address-Point | Slot Count |
| --- | --- | ---: |
| `ClientInstance` | `0x1388fe70` | `400` |
| `BlockSource` | `0x13d6dcd0` | `67` |
| `Actor` | `0x13cf56e8` | `137` |
| `Player` | `0x13d42cd8` | `247` |
| `LocalPlayer` | `0x139f6ea0` | `247` |

## 4. Breaking Changes vs. `1.26.52` (OG)

### Break #1 — ~~`ClientInstance::update(bool)` (`0x09b6ed98`)~~ (see retraction above)

- **Cause:** Clang 19.0.1 register allocation spilled 5 callee-saved register pairs instead of 6 and loaded `TPIDR_EL0` into `x23` (`57 D0 3B D5`) instead of `x25` (`59 D0 3B D5`), leaving OG `1.26.52` with 0 signature hits.
- **Verified `1.26.60` entry (`0x09b6ed98`, clean boundary after caller `bl`, zero PC-relative instructions in first 16 B, non-sret ABI since `x8` is overwritten immediately):**
  ```text
  0x09b6ed98: FD 7B BB A9  stp x29, x30, [sp, #-0x50]!
  0x09b6ed9c: FC 67 01 A9  stp x28, x25, [sp, #0x10]
  0x09b6eda0: F8 5F 02 A9  stp x24, x23, [sp, #0x20]
  0x09b6eda4: F6 57 03 A9  stp x22, x21, [sp, #0x30]
  0x09b6eda8: F4 4F 04 A9  stp x20, x19, [sp, #0x40]
  0x09b6edac: FD 03 00 91  mov x29, sp
  0x09b6edb0: FF 03 09 D1  sub sp, sp, #0x240
  0x09b6edb4: 57 D0 3B D5  mrs x23, tpidr_el0
  0x09b6edb8: F3 03 00 AA  mov x19, x0
  0x09b6edbc: F4 03 01 2A  mov w20, w1
  0x09b6edc0: E8 16 40 F9  ldr x8, [x23, #0x28]
  0x09b6edc4: A8 83 1F F8  stur x8, [x29, #-8]   (dead-callback body, see retraction)
  0x09b6edc8: 08 00 40 F9  ldr x8, [x0]
  0x09b6edcc: 08 B5 42 F9  ldr x8, [x8, #0x568]   ; vtable[173]
  0x09b6edd0: 00 01 3F D6  blr x8
  ```
- **Resolution in Newer Support:** 8..4 store-pair longest-first table with `57`/`5?` `TPIDR_EL0` nibble mask (`hits == 1` across full 342 MiB image) + register-generalized anchor fallback (`hits == 1`, rewinds cleanly across pre-existing 16 B inline detour stubs and `PACIASP`/`BTI`).

### Break #2 — `ClientInstance` Vtable `-1` Slot Shift

| Method | `1.26.52` Slot | `1.26.60` Slot | `1.26.60` RVA | Notes |
| --- | --- | --- | --- | --- |
| `ClientInstance::getRegion()` | `31` (`+0xF8`) | **`30` (`+0xF0`)** | `0x09b7f57c` | Locks `this+0x240` WeakRef -> `Actor::tryGetFromEntity` -> `cbz x0` -> tail `b Actor::getDimensionBlockSource` (`0x0fd827a0`) |
| `ClientInstance::getLocalPlayer() const` | `32` (`+0x100`) | **`31` (`+0xF8`)** | `0x09b7f610` | Unique `hits == 1`; calls `LocalPlayer::tryGetFromEntity` (`0x0af67fb0`, `94` opcode byte distinguishes from slot 41 `getCameraEntity` @ `0x09b8659c` which uses `95`) |
| *(removed/stubbed)* | — | `32` (`+0x100`) | `0x09b7f680` | Bare `RET` (`C0 03 5F D6`) |

- **Why critical:** Calling old slot `31` for `getRegion()` on `1.26.60` actually invoked `getLocalPlayer()`, returning a `LocalPlayer*` that would be passed as `BlockSource*` into `isSolidBlockingBlock` (vtable type confusion).
- **Resolution in Newer Support:** Direct unique signature resolution for both `getRegion` and `getLocalPlayer`, backed by `resolveClientVtablePair()` (defaults `(30, 31)`, tracks future shifts, rejects bare `RET` stubs and self-aliasing) plus `validateRegionForBlockSolid()` (`region != player`, `region != client`, valid vtable with live code pointers at slot `2` and the decoded `isSolidBlockingBlock` slot).

### Break #3 — `Actor::mStateVectorComponent` Offset `+0x208` -> `+0x228`

- **`Actor` / `Player` / `LocalPlayer` slot `13` (`+0x68`) @ `0x0fd8e62c` (`Actor::getPosition`):**
  ```text
  08 14 41 F9  ldr x8, [x0, #0x228]
  00 05 40 2D  ldp s0, s1, [x8]
  02 09 40 BD  ldr s2, [x8, #8]
  C0 03 5F D6  ret
  ```
- **Cross-confirmed by slot `23` (`+0xB8`) @ `0x0fd9b858` (`Actor::setPosDelta`):**
  ```text
  08 14 41 F9  ldr x8, [x0, #0x228]
  29 08 40 B9  ldr w9, [x1, #8]
  2A 00 40 F9  ldr x10, [x1]
  09 21 00 B9  str w9, [x8, #0x20]
  0A 0D 00 F9  str x10, [x8, #0x18]
  C0 03 5F D6  ret
  ```
- `StateVectorComponent` internal layout is unchanged: `mPos = +0x00` (3x `float`), `mPosPrev = +0x0C`, `mPosDelta = +0x18`.
- **Resolution in Newer Support:** Default `0x228` + read-only runtime vtable instruction auto-decoder (`decodeActorStateVectorOffset`) with companion cross-confirmation, adapting automatically if a future `1.26.70+` build shifts `Actor` fields or vtable indices again.

## 5. `BlockSource::isSolidBlockingBlock(BlockPos const&)` (Unchanged ABI)

- Resolved uniquely (`hits == 1`) at **`0x1037352c`** (`BlockSource` slot `54`, `+0x1B0`):
  ```text
  09 00 40 F9  ldr x9, [x0]
  23 08 40 B9  ldr w3, [x1, #8]
  28 08 40 29  ldp w8, w2, [x1]
  24 DD 40 F9  ldr x4, [x9, #0x1b8]   ; BlockSource slot 55 (0x103734cc)
  E1 03 08 2A  mov w1, w8
  80 00 1F D6  br x4
  ```
- Slot `55` (`0x103734cc`) calls `this->vtable[2]` (`getBlock`) and forwards to `Block::isSolidBlockingBlock` (`0x109f8da8`).
- Newer Support decodes the thunk's target vtable slot dynamically (`decodeBlockSolidThunkSlot`) and supports alternative Clang register/load schedules for `1.26.70+`.
