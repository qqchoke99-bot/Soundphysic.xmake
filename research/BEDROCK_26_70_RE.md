# Bedrock 26.70 Android arm64 investigation (in progress)

The user supplied the split library archive in `qqchoke99-bot/super-winner`.
The libraries were inspected in temporary storage; they are not distributed
with SPZR. This is a static audit, not proof that an Android mod is safe or
working in game.

| Library | SHA-256 | Build ID |
| --- | --- | --- |
| libminecraftpe.so | `4058988bd6af48371201d46ef54795a495f44d33b9bc87a00223654f89072c26` | `c49cfa3e05869104c8915406b8865945b9d9c8a7` |
| libfmod.so | `01814b5cc4dd17f730c18af12bade4071fc1dd033c4dbc603eb6b2c6798b47da` | `1f314584f914ca1f5fe2a58fbcbf4b0d` |

## Findings

* Current Newer Support signatures have one exact masked hit each for the
  update entry (`0x090ae44c`), region getter (`0x090b28e4`), player getter
  (`0x090b297c`), and position solidity thunk (`0x0fca1bf8`). The update
  prologue preserves `x0`, `w1`, and `w2` like the previously audited build.
  Exact pattern uniqueness alone is not proof of a callable ABI.
* One read-only pointer table contains update at `0x13a7e758`, region at
  `0x13a7e768`, and player at `0x13a7e770`. The first two are **two slots apart**,
  rather than the older six. The table's primary address point and absolute
  slot indices have not been independently proven. Solidity thunk forwards to
  vtable offset `0x1c0` (slot 56) rather than the older `0x1b8` (slot 55).
* The anchored resolver now accepts a separately signature-resolved update
  pointer only if update, region and player each occur exactly once, the
  getter entries are adjacent, the update is within eight preceding slots,
  and the update prologue verifies. This supports the observed relative
  arrangement without assuming an unverified absolute 26.70 slot. Existing
  fallback behavior is unchanged; this alone is not end-to-end validation.
* 26.70's FMOD binary differs from 26.62. Its exported C++ `System::getVersion`
  now takes two output pointers. Static disassembly writes `0x00020315` and
  `0x000290be` to those pointers. `createDSP`'s observed internal copy uses
  216 bytes, but that is not sufficient to establish the DSP callback ABI,
  plugin SDK compatibility, all resolved C++ method signatures, audio thread
  behavior, or lifecycle. 26.70 must not be marked production-compatible until
  those are checked and tested on device.

`tools/audit_bedrock_2670.py` reproduces the hash-gated signature and pointer
observations using supplied libraries. It never calls the game or bundles any
binary. The former Android workflow's 26.52 build has been replaced by a separate,
explicitly experimental 26.70 profile (`SPZR_TARGET_2670=ON` plus
`SPZR_NEWER_SUPPORT=ON`); the distinct 26.62 Newer Support build remains.
The 26.70 profile requires four audited method RVAs before installing the game
hook or audio taps, and refuses to use a guessed actor-position offset if
vtable decoding fails. This is not a cryptographic fingerprint. The header
fixture for the 26.70 getter at `0x0f56ac98` decodes `+0x230`; identity as the
live LocalPlayer getter still needs device confirmation.

Follow-up checks against FMOD's public 2.03 Unity bindings at commit
`5097b9ee7cacb944205914362becaff4d00869a5` show version `0x00020315`, the
same ordered DSP description fields, the same first two DSP state pointers,
and the same read-callback arguments. In the supplied binary, the creation
path copies a 216-byte description, and a plugin-related path compares a
version field with `110`. All 19 distinct FMOD symbols referenced by the
source are exported. These observations strengthen ABI confidence but do not
prove callback, plugin, lifecycle, or device behavior. Do not distribute this
as a validated stable 26.70 build before the Android build and in-game checks.
