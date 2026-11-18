# Minecraft Bedrock 1.26.62 (`26.62`) Android `arm64-v8a` Reverse-Engineering Report

Dual-binary (1.26.60 **and** 1.26.62) static audit of the Minecraft Bedrock Android
`arm64-v8a` runtime, performed for **SPZR Newer Support `0.1.9.8-mc26.60+`**. Every
claim below was checked on **both** binaries rather than extrapolated from one, because
`0.1.9.6` shipped a wrong frame-hook target that a single-binary audit could not catch
(see `research/BEDROCK_26_60_RE.md` → RETRACTION).

## 1. Audited Binaries

| Library | Size (bytes) | SHA-256 | Notes |
| --- | ---: | --- | --- |
| `libminecraftpe.so` (1.26.60) | `342,231,392` | `4e7f97ecf1989edfaa7ca4805acc907a63bd4c56f1b1965079b2c47f63e3a7c4` | Clang/LLD 19.0.1, 16 KiB aligned, primary `_ZTV14ClientInstance` `0x1388fe70` |
| `libminecraftpe.so` (1.26.62) | `342,231,392` | `4de40e1d…65283d8` (Build ID `c60fa32908019eecae39ebfe7bac5755dc35cde2`) | Clang/LLD 19.0.1, 16 KiB aligned, primary `_ZTV14ClientInstance` `0x138904b0` |
| `libfmod.so` (both) | `1,179,776` | `cccad0a7e5cd5c975bb40979c418a66ca8448536549ff5ca352826180c605a6e` | Build ID `4b8a6d0f35523701689a1db408d649a9` — **byte-identical to 1.26.52** |

`libfmod.so` is unchanged across 1.26.52 → 1.26.62: all 21 symbols SPZR resolves are
present, `FMOD_DSP_DESCRIPTION` is still 216 B at SDK 110, and the 3D `playSound` /
`set3DAttributes` / `set3DListenerAttributes` wrappers sit at `+0xddbc0` / `+0xd0f34` /
`+0xdcf54`. The taps themselves were never the 1.26.60+ problem.

## 2. The Frame Hook: `ClientInstance::update(bool, bool)`

**Slot 24 (`+0xC0`) of the primary `_ZTV14ClientInstance`.** Not `0x09b6ed98`/`0x09b6ee58`
— that address is a dead non-virtual UI/screen callback with no vtable slot (see the
retraction in the 1.26.60 report).

| Build | Primary vtable address-point | Slot 24 RVA | Slot 24 absolute (base `0x13890000`-ish mapping aside) |
| --- | --- | --- | --- |
| `1.26.60` | `0x1388fe70` | `0x09b7b278` | `_ZTV + 16 + 24*8` |
| `1.26.62` | `0x138904b0` | `0x09b7b338` | `_ZTV + 16 + 24*8` |

RTTI chain, identical shape on both builds:

```text
_ZTS14ClientInstance   1.26.60: 0x2c57ed7   1.26.62: 0x2c57f17
_ZTI14ClientInstance   1.26.60: 0x13890f40  1.26.62: 0x13891580
_ZTV14ClientInstance   1.26.60: 0x1388fe60  1.26.62: 0x138904a0
address point (+16)    1.26.60: 0x1388fe70  1.26.62: 0x138904b0
```

The 1.26.60 vtable has a **secondary base-subobject vtable** at `_ZTV + 0xE18`
(`offset_to_top == -32`); a resolver that only checks "points at `_ZTI`" would find two
vtables. `0.1.9.8` requires `offset_to_top == 0`, which selects exactly one.

### 2.1 Verified slot map (identical slot indices on both builds)

| Slot | Method | 1.26.60 RVA | 1.26.62 RVA | Notes |
| ---: | --- | --- | --- | --- |
| 21 | `resetGameSession` | `0x9b7ae98` | `0x9b7af58` | |
| 22 | `tick` | `0x9b7b004` | `0x9b7b0c4` | bare `ret` stub |
| 23 | `frameUpdate` | `0x9b7b07c` | `0x9b7b13c` | saves **`x1`** (pointer) — must be rejected |
| **24** | **`bool update(bool, bool)`** | **`0x9b7b278`** | **`0x9b7b338`** | the frame driver |
| 25 | `preFrameTick` | `0x9b7b008` | `0x9b7b0c8` | |
| 26 | `endFrame` | `0x9b7f60c` | `0x9b7f6cc` | bare `ret` stub |
| 27 | `getFrameAlpha` | `0x9b7fa70` | `0x9b7fb30` | |
| 28 | `startSubClientLateJoin` | `0x9b7be18` | `0x9b7bed8` | saves `x3` — reject |
| 29 | `setupClientGame` | — | — | **sret** in `x8`, saves `x2`/`x3` — reject |
| **30** | **`getRegion()`** | **`0x9b7f57c`** | **`0x9b7f63c`** | anchor |
| **31** | **`getLocalPlayer() const`** | **`0x9b7f610`** | **`0x9b7f6d0`** | anchor |

`kUpdateToRegionSlotDelta == 6` is what makes the vtable path survive a future
`IClientInstance` slot insertion: `update` is always six slots before `getRegion`.

### 2.2 The head is byte-identical on 1.26.60 and 1.26.62

```text
E8 0F 19 FC   str  d8, [sp, #-0x70]!
FD 7B 01 A9   stp  x29, x30, [sp, #0x10]
FC 6F 02 A9   stp  x28, x27, [sp, #0x20]
FA 67 03 A9   stp  x26, x25, [sp, #0x30]
F8 5F 04 A9   stp  x24, x23, [sp, #0x40]
F6 57 05 A9   stp  x22, x21, [sp, #0x50]
F4 4F 06 A9   stp  x20, x19, [sp, #0x60]
FD 43 00 91   add  x29, sp, #0x10
FF 03 13 D1   sub  sp, sp, #0x4c0        ; split frame: 0x70 + 0x4c0
59 D0 3B D5   mrs  x25, tpidr_el0
DA 1B 98 52   movz w26, #0xc0de
F5 03 02 2A   mov  w21, w2               ; allowGameUpdate
28 17 40 F9   ldr  x8, [x25, #0x28]
F4 03 01 2A   mov  w20, w1               ; isInitFinished
F3 03 00 AA   mov  x19, x0               ; this
BA D5 BB 72   movk w26, #0xdead, lsl #16
A8 03 1E F8   stur x8, [x29, #-0x20]    ; stack canary (frame is 0x10, so canary sits below it)
08 00 40 F9   ldr  x8, [x0]              ; first virtual call
```

Facts that the verifier relies on:

- **`-4` is the tail `b` of the preceding function** — this really is the entry.
- **One `ret` in the whole 2,976 B body**, at `+0x6b0` (`0x9b7b928` / `0x9b7b9e8`).
- **Zero PC-relative instructions in the first 68 B** — safe to relocate.
- **Non-sret** (`x8` is immediately overwritten) and **no FP parameters**
  (`w0 = bool isInitFinished` after `this`).
- Split SP (`0x70` pre-index + `0x4c0` sub) is why a naive "one `sub sp, #imm`" check
  fails, and why `0.1.9.8` requires `>= 0x180` of *combined* frame.

### 2.3 Signature variants (`hits` per variant, unhooked)

Ordered longest → shortest; `0.1.9.8` accepts only exact-unique hits and then rewinds
with `arm64::normalizeFunctionEntry()`.

| Variant | Bytes covered | 1.26.60 hits | 1.26.62 hits | Match offset |
| ---: | --- | ---: | ---: | --- |
| 0 | full 68 B head (from `+0x00`) | 1 | 1 | `+0x00` |
| 1 | from `+0x04` (drops `str d8`) | 1 | 1 | `+0x04` |
| 2 | non-FP-spill `stp x29,x30,[sp,#-N]!` form | 0 | 0 | — |
| 3 | from `+0x10` (3 surviving STPs) | 1 | 1 | `+0x10` |
| 4 | from `+0x14` (2 surviving STPs) | 1 | 1 | `+0x14` |
| 5 | relaxed canary tail | 1 | 1 | `+0x14` |

Variant 2 is retained deliberately: it has 0 hits on today's builds but is the shape a
future non-FP-spill lowering would take. Uniqueness is enforced per variant, so a zero
hit costs nothing.

### 2.4 Pre-existing detour stubs

Hooking a function that another mod already hooked is the normal case on LeviLauncher
(its own overlay, GlossHook `libpreloader.so`, and other preload mods all patch
`ClientInstance::update`). Simulated stub rewinds, all verified to land on `+0x00` on
both builds:

| Stub | Shape | Resolves via | Rewound |
| ---: | --- | --- | ---: |
| 0 B | unhooked | variant 0 | 0 |
| 4 B | `b imm26` (near island) | variant 1 | 4 |
| 8 B | `adrp x16, page; br x16` | variant 3 | 16 |
| 12 B | `adrp; add; br` | variant 3 | 16 |
| 16 B | `ldr x18, #8; br x18; .quad dst` (GlossHook, Scudo `0xb4…` TBI target) | variant 3 | 16 |
| 20 B | `ldr x18, #12; br x18; nop; .quad dst` | variant 4 | 20 |

A 20 B stub displaces the `str d8` opener **and** the first store pair, which is why
`normalizeFunctionEntry()` gained a "0-frame" rewind path (Case C): it verifies the stub,
requires `add/mov x29, sp` immediately after it, and demands a real `sub sp, sp, #imm`
before accepting the entry.

## 3. `getRegion()` / `getLocalPlayer()`

Both are still uniquely matchable, and both moved **-1 slot** relative to 1.26.52:

| Method | 1.26.52 slot | 1.26.60/1.26.62 slot | Signature hits (both builds) |
| --- | ---: | ---: | --- |
| `getRegion()` | 31 (`+0xF8`) | **30 (`+0xF0`)** | 1/1 |
| `getLocalPlayer() const` | 32 (`+0x100`) | **31 (`+0xF8`)** | 1/1 |
| *(stubbed slot)* | — | 32 (`+0x100`) | bare `RET` |

`getRegion` locks the `this+0x240` WeakRef, calls `Actor::tryGetFromEntity`, checks the
stack canary, then tail-calls `Actor::getDimensionBlockSource`. `getLocalPlayer` uses the
`94` opcode byte for `LocalPlayer::tryGetFromEntity`, which is what separates it from
slot 41 `getCameraEntity` (`95`) — the near-miss decoy that a looser pattern would hit.

Calling 1.26.52's slot 31 on these builds returns a `LocalPlayer*` where a
`BlockSource*` is expected, i.e. type confusion inside `isSolidBlockingBlock`. `0.1.9.8`
therefore cross-checks the `(slot-1, slot)` pair at runtime and validates every returned
region (`!= player`, `!= client`, live `getBlock` at vtable slot 2 and a live code
pointer at the decoded `isSolidBlockingBlock` slot).

## 4. `Actor::mStateVectorComponent` → `+0x228`

Unchanged from the 1.26.60 report but re-verified on 1.26.62, across `Actor`, `Player`
and `LocalPlayer`:

| Build | Slot 13 `getPosition` | Slot 23 `setPosDelta` |
| --- | --- | --- |
| `1.26.60` | `0x0fd8e62c` (`ldr x8,[x0,#0x228]; ldp s0,s1,[x8]; ldr s2,[x8,#8]; ret`) | `0x0fd9b858` |
| `1.26.62` | `0x0fd8ed18` | `0x0fd9bf44` |

`StateVectorComponent` layout is unchanged: `mPos = +0x00`, `mPosPrev = +0x0C`,
`mPosDelta = +0x18`. `0x228` is the default; `decodeActorStateVectorOffset()` re-derives
it read-only from the live `LocalPlayer` vtable so a future shift needs no code change.

## 5. `BlockSource::isSolidBlockingBlock`

| Build | Vtable | Slot 54 thunk | Slot 55 impl | `getBlock` (slot 2) |
| --- | --- | --- | --- | --- |
| `1.26.60` | `0x13d6dcd0` | `0x1037352c` | `0x103734cc` | — |
| `1.26.62` | `0x13d6e328` | `0x10373c18` | `0x10373bb8` | `0x10371934` |

Signature `hits == 1` on both. The thunk forwards `(this, pos.x, pos.y, pos.z)` to
`vtable[55]` (`+0x1B8`), which calls `vtable[2] getBlock` and then
`Block::isSolidBlockingBlock`. `decodeBlockSolidThunkSlot()` reads the slot from the
thunk itself, so a future `+2` slot insertion needs no table edit.

## 6. `libfmod.so` Loading

`libfmod.so` is loaded from
`/data/data/<package>/files/minecraft_libs/Minecraft_<version>/arm64/libfmod.so` — a
**private absolute path**, not a linker-visible soname. `RTLD_NOLOAD` happens to work
today because the game `dlopen`s it by that path in the same namespace, but 1.26.70+
introduces `nativeLoadMinecraftRuntime`, which loads the runtime into its own namespace.
`0.1.9.8` therefore resolves FMOD through a three-step cascade
(`src/audio/FmodLookup.hpp`):

1. `dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD)` + `dlsym` (today's path).
2. `dl_iterate_phdr` → full `dlpi_name` → `dlopen(path, RTLD_NOLOAD)` + `dlsym`.
3. Read-only ELF `PT_DYNAMIC` walk over the already-mapped image: `DT_GNU_HASH`
   (bloom filter + buckets + cuckoo-free chain walk) and `DT_HASH`, with
   `DT_SYMTAB`/`DT_STRTAB`/`DT_STRSZ`/`DT_SYMENT` from the dynamic section.

Step 3 rejects `STT_GNU_IFUNC`, undefined/`SHN_UNDEF` symbols, and anything whose
address is not inside a readable **executable** `PT_LOAD`, so it returns either a
genuine callable wrapper or null — never a guess.

The runtime library path is also logged at attach time
(`runtime library: path=… version=…`), because "which build is this user on" is not
otherwise recoverable from a log.

## 7. Device-Confirmed Failure Mode of `0.1.9.6`

A 1.26.62 session (base `0x78d376e000`) logged:

```text
ClientInstanceUpdate entry 0x78dd2dce58 (matched=0x78dd2dce58, variant=3, ... preindex-entry)
ClientInstanceGetLocalPlayer resolved at 0x78dd2ed6d0 (slot 31)
ClientInstanceGetRegion resolved at 0x78dd2ed63c (slot 30)
BlockSolid thunk vtable slot=55 (0x1b8, decoded=true)
hook installed (preloader): target=0x78dd2dce58 ...
...
gameUpdateFrames = 0     (also 0 at unload, with playSoundCalls = 79)
```

`0x78dd2dce58 - 0x78d376e000 = 0x09b6ee58` — the dead UI callback. Helpers resolved,
hook installed, FMOD tapped, and the frame counter never moved. `0.1.9.8` computes the
same RVA at install time and **refuses to keep the hook** if it lands on
`0x09b6ed98`/`0x09b6ee58`, naming the cause instead of failing silently.

## 8. Validation

- Host suite: 1.26.60/1.26.62 byte-exact fixtures for slot 24 (all six variants, plus
  the 0/4/8/12/16/20 B stub rewinds), the four decoys (`frameUpdate`, `setupClientGame`,
  `requestLeaveGame`, bare `RET`), the RTTI `_ZTS → _ZTI → _ZTV` chain with a decoy
  name and a `-32` secondary vtable, the 2-bool detour ABI (`(x0,x1,x2,w0)` preserved),
  and the FMOD lookup cascade.
- Both editions are compiled and tested (`SPZR_NEWER_SUPPORT=OFF` and `ON`); the OG
  1.26.52 code paths are unchanged.
- `release/SPZR-EFX-0_1_9_8.{zip,levipack}` must stay byte-identical
  (`4bb2d0fd…93b2c`) — Newer Support ships as a separate package.

## 9. Why the same bug shipped twice: it was invisible in the log

Two gaps made a fully-installed-but-inert hook look healthy:

1. **`spzr-log.txt` was the only sink for direct diag lines.** `spzr::diag::logPrint()`
   is called directly by the state dump and by `SPZR_LOG_RAW`, and never touched logcat,
   so `adb logcat -s "SPZR Newer Support"` showed nothing at all while the file was
   complete. `0.1.9.8` mirrors every `logPrint()` line to logcat (liblog, already linked
   via `pl::log::Logger`) before writing the file, and does so even when the file sink is
   closed.
2. **The tap teardown note was wrong in a misleading way.** `installed = off` at unload
   printed `reason = (no attempt recorded)`, which reads as "install never ran" even
   though the counters next to it proved it had run (`playSoundCalls = 79`). The message
   now says the tap was attached earlier and detached by teardown, and a genuine
   "libfmod.so not mapped yet" retry records its own reason.

Together with the RVA guard (§7), a stale or mis-targeted build now says so in both the
file and logcat instead of failing silently.
