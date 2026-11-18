# What your 1.26.62 log proved, and what 0.1.9.8 changes

## TL;DR

You were running **SPZR Newer Support 0.1.9.6**, which hooked the **wrong function**.
The hook was installed, the FMOD tap was attached, 79 `playSound` calls were counted —
and `gameUpdateFrames = 0`, so no acoustics ever ran. The fix is committed and built.

## The exact proof (from your log)

```text
ClientInstanceUpdate entry 0x78dd2dce58 (matched=0x78dd2dce58, variant=3, ... preindex-entry)
ClientInstanceGetLocalPlayer resolved at 0x78dd2ed6d0 (slot 31)
ClientInstanceGetRegion      resolved at 0x78dd2ed63c (slot 30)
BlockSolid thunk vtable slot=55 (0x1b8, decoded=true)
...
gameUpdateFrames = 0     (also 0 at unload, with playSoundCalls = 79)
```

Your `getLocalPlayer` address pins the load base:

```text
0x78dd2ed6d0 - 0x09b7f6d0 (real 1.26.62 getLocalPlayer) = 0x78d376e000
0x78dd2dce58 - 0x78d376e000                                = 0x09b6ee58
```

`0x09b6ee58` is the **dead non-virtual UI screen callback** my earlier 1.26.60 report
mis-identified as `ClientInstance::update`. It has no vtable slot and the frame loop never
calls it. That is why the tap worked (it hooks `libfmod.so`, which is fine) but nothing
else did.

## What changed in 0.1.9.8

| | 0.1.9.6 (broken) | 0.1.9.8 |
| --- | --- | --- |
| Hook target | `0x09b6ed98` / `0x09b6ee58` (dead UI callback) | **slot 24 (+0xC0)** of `_ZTV14ClientInstance` → `0x09b7b278` / `0x09b7b338` |
| ABI | `void *(void*, bool)` | `uint64_t(void*, u64, u64, u64, u64)` — forwards `(x0,x1,x2)`, returns untouched `x0` |
| Resolution | prologue pattern + anchor | pattern **+** 2-bool anchor **+** RTTI `_ZTS14ClientInstance → _ZTI → _ZTV+16` vtable, all three cross-checked |
| Chaining | 16 B stubs | 4/8/12/16/20 B stubs, including the case where the `str d8` opener was displaced |
| `libfmod.so` | `RTLD_NOLOAD` on the soname only | soname → full path (your `Minecraft_1.26.62.1/arm64/libfmod.so`) → in-memory ELF `DT_GNU_HASH`/`DT_HASH` |
| Logging | file only | **file + logcat** |

Both 1.26.60 and 1.26.62 were verified: the 72-byte head of slot 24 is byte-identical on
both, and every one of the six signature variants hits exactly once on each binary.

## Install this instead

`SPZR-Newer-Support-0_1_9_8-mc26_60.levipack` (or the `.zip`), from the CI artifacts.
Enable only that edition; do not enable the old `0.1.9.6` package at the same time.

## What the log should now say

```text
runtime library: path=/data/data/org.levimc.launcher/files/minecraft_libs/Minecraft_1.26.62.1/arm64/libminecraftpe.so version=1.26.62.1
ClientInstanceUpdate cross-verified: RTTI vtable slot 24 (+0xc0) == pattern target 0x... , existingStub=0B
ClientInstanceUpdate verified at RVA 0x9b7b338 (1.26.62 build, slot 24)
first game frame active: client=... vtable=...
```

`gameUpdateFrames` should climb past 0 within a second of the world loading.

If it does not, the log now names the reason instead of going quiet. In particular, if it
ever says:

```text
REFUSING to keep the hook: 0x... is RVA 0x9b6ee58, the dead non-virtual UI screen callback ...
```

then a stale 0.1.9.6 library is still installed and the package was not replaced.

## Logcat

Previously only the preloader logger reached logcat, so the entire state dump existed only
in `spzr-log.txt`. Every diagnostic line is now mirrored to logcat as well:

```bash
adb logcat -s "SPZR Newer Support"
```

The file is still written next to the mod (`spzr-log.txt`, previous run kept as
`spzr-log.prev.txt`), so either source works. Two other message fixes: the tap teardown
line no longer says `(no attempt recorded)` when the tap actually ran and was detached by
teardown, and a genuine "FMOD not mapped yet" retry records its own reason.
