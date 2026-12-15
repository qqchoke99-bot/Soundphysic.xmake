#pragma once

// Bedrock 1.26.60 / 1.26.62+ ("Newer Support") AArch64 signatures, verified
// offsets, and forward-compatible runtime vtable/instruction verifiers.
//
// Ground-truth verified against BOTH Minecraft Bedrock 1.26.60 and 1.26.62
// Android arm64-v8a runtime binaries (and cross-checked against IClientInstance,
// ClientInstance, BlockSource, and Actor C++ declarations):
//   * 1.26.60 libminecraftpe.so (342,231,392 B, SHA-256 4e7f97ec...763e3a7c4, Clang/LLD 19.0.1)
//   * 1.26.62 libminecraftpe.so (342,231,392 B, SHA-256 4de40e1d...65283d8, Clang/LLD 19.0.1,
//     Build ID c60fa32908019eecae39ebfe7bac5755dc35cde2)
//   * 1.26.60 & 1.26.62 libfmod.so (1,179,776 B, Build ID 4b8a6d0f35523701689a1db408d649a9,
//     identical to 1.26.52; all FMOD exports & 216 B FMOD_DSP_DESCRIPTION SDK 110 intact)
//
// Verified 1.26.60 / 1.26.62 breaking changes relative to 1.26.52 (OG):
//   1. `virtual bool ClientInstance::update(bool isInitFinished, bool allowGameUpdate)`
//      (primary vtable slot 24, +0xC0; 1.26.60 @ RVA 0x09b7b278 [vt 0x1388fe70],
//      1.26.62 @ RVA 0x09b7b338 [vt 0x138904b0]):
//        - Gained a second bool parameter (`w2 = allowGameUpdate`) and returns `bool` (`w0`).
//        - Opens with `str d8, [sp, #-0x70]!` + 6 GPR STPs + `add x29, sp, #0x10` +
//          `sub sp, sp, #0x4c0` + `mrs x25, tpidr_el0` + saves `(w2, w1, x0)` (zero
//          PC-relative instructions in the first 68 bytes; non-sret; zero FP params).
//        - Note: RVA 0x09b6ed98 (26.60) / 0x09b6ee58 (26.62) was a non-virtual UI screen
//          callback, NOT `ClientInstance::update`, so 0.1.9.6 never ticked the frame loop.
//   2. ClientInstance primary vtable shifted by -1 slot vs 1.26.52:
//        - slot 24 (+0xC0)  = ClientInstance::update(bool, bool) @ 0x09b7b278 / 0x09b7b338
//        - slot 30 (+0xF0)  = ClientInstance::getRegion()        @ 0x09b7f57c / 0x09b7f63c
//        - slot 31 (+0xF8)  = ClientInstance::getLocalPlayer()   @ 0x09b7f610 / 0x09b7f6d0
//        - slot 32 (+0x100) = setupPrimaryClientEditorManager()  @ 0x09b7f680 / 0x09b7f740 (`RET`)
//   3. Actor::mBuiltInComponents.mStateVectorComponent shifted +0x20 from +0x208 to +0x228:
//        - Actor/Player/LocalPlayer slot 13 (+0x68) @ 0x0fd8e62c (26.60) / 0x0fd8ed18 (26.62):
//            `ldr x8, [x0, #0x228]; ldp s0, s1, [x8]; ldr s2, [x8, #8]; ret`
//        - Actor/Player/LocalPlayer slot 23 (+0xB8) @ 0x0fd9b858 (26.60) / 0x0fd9bf44 (26.62):
//            `ldr x8, [x0, #0x228]; ... str w9, [x8, #0x20]; str x10, [x8, #0x18]; ret`
//        - StateVectorComponent layout unchanged: mPos +0x00, mPosPrev +0x0C, mPosDelta +0x18.
//   4. BlockSource::isSolidBlockingBlock(BlockPos const&) (slot 54, +0x1B0)
//      @ 0x1037352c (26.60) / 0x10373c18 (26.62):
//        - Forwards `(this, pos.x, pos.y, pos.z)` to slot 55 (+0x1B8) @ 0x103734cc / 0x10373bb8
//          -> slot 2 `getBlock` @ 0x10371934 -> `Block::isSolidBlockingBlock`.
//
// Defensive compatibility measures (not a zero-crash or 26.70 support guarantee):
//   * `ClientInstance::update(bool, bool)` is resolved BOTH by exact signature variants
//     (covering unhooked and 4 B / 8 B / 12 B / 16 B GlossHook X18 Scudo-TBI / 20 B
//     pre-existing detour stubs) AND cross-verified against the RTTI-anchored primary
//     `ClientInstance` vtable (slot 24, tracking slot shifts relative to `getRegion`),
//     so a non-virtual lookalike can NEVER hijack the frame hook and future Clang
//     instruction rescheduling still resolves cleanly.
//   * Detour forwards `(x0, x1, x2, x3, x4)` and returns the full 64-bit `x0` untouched,
//     preserving `isInitFinished` (`w1`), `allowGameUpdate` (`w2`), and the `bool` return (`w0`).
//   * Every signature table requires exact uniqueness (`hits == 1`); ambiguity refuses.
//   * `getRegion` / `getLocalPlayer`, `Actor::mStateVectorComponent`, and `BlockSource`
//     vtable slots are all verified read-only before calling or binding.

#include <cstddef>
#include <cstdint>

namespace sprbedrock::bedrock::newer2660 {

// Guard for the specific user-supplied 26.70 Android image. Matching RVAs
// and signatures reduces risk; it does not replace a verified build ID.
inline constexpr bool matches2670Fingerprint(std::uintptr_t base,
    std::uintptr_t update, std::uintptr_t region, std::uintptr_t player,
    std::uintptr_t solid) noexcept {
    constexpr std::uintptr_t maxRva = 0x0fca1bf8u;
    if (!base || base > UINTPTR_MAX - maxRva) return false;
    return update == base + 0x090ae44cu && region == base + 0x090b28e4u &&
           player == base + 0x090b297cu && solid == base + maxRva;
}

inline constexpr std::size_t kDefaultClientUpdateSlot = 24;    // +0xC0: bool update(bool, bool)
inline constexpr std::size_t kDefaultGetRegionSlot = 30;       // +0xF0: BlockSource* getRegion()
inline constexpr std::size_t kDefaultGetLocalPlayerSlot = 31;  // +0xF8: LocalPlayer* getLocalPlayer() const
inline constexpr std::size_t kUpdateToRegionSlotDelta =
    kDefaultGetRegionSlot - kDefaultClientUpdateSlot;          // 6 slots
inline constexpr std::size_t kDefaultActorStateVectorOffset = 0x228;
inline constexpr std::size_t kDefaultBlockSolidVtableSlot = 55; // +0x1B8

// Ordered strictly LONGEST prefix -> SHORTEST prefix, followed by
// `arm64::normalizeFunctionEntry()` to rewind over leading `STR D8, [SP, #-0x70]!`,
// `STP`, `SUB SP`, `PACIASP`, or any pre-existing 4 B..20 B inline detour stub.
// Every active variant below is verified `hits == 1` across the entire 325.6 MiB
// executable segment of BOTH 1.26.60 (@ 0x09b7b278) and 1.26.62 (@ 0x09b7b338).
inline constexpr const char* kClientUpdatePatterns[] = {
    // [0] Exact 1.26.60 & 1.26.62 primary (@ 0x09b7b278 / 0x09b7b338, +0x00):
    //     STR D8,[SP,#-0x70]! + 6 GPR STPs + ADD X29,SP,#0x10 + SUB SP,SP,#0x4c0 +
    //     MRS X25,TPIDR_EL0 + MOVZ W26,#0xc0de + MOV W21,W2 + LDR X8,[X25,#0x28] +
    //     MOV W20,W1 + MOV X19,X0 + MOVK W26,#0xdead,LSL #16
    "E? 0F 1? FC FD 7B 01 A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 43 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    // [1] 6 GPR STPs from [SP,#0x10] (+0x04 -> rewinds -4 B over STR D / STP D,D /
    //     SUB SP opener or a pre-existing 4 B `B imm26` near-island detour stub)
    "FD 7B 01 A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 43 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    // [2] Non-FP-spill forward-compat: STP X29,X30,[SP,#-N]! + 5 GPR STPs + MOV X29,SP
    "FD 7B B? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    // [3] 3 surviving GPR STPs (+0x10 -> chains cleanly onto 8 B, 12 B, and 16 B
    //     GlossHook X18 Scudo-TBI / Dobby X17 / ShadowHook X16 detour stubs, rewinding
    //     -16 B to exact entry; also covers shorter future prologues)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    // [4] 2 surviving GPR STPs (+0x14 -> chains cleanly onto 20 B MOVZ+3xMOVK+BR or
    //     GlossHook Jump128 detour stubs, rewinding -20 B to exact entry)
    "? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? 1B 98 52 F? 03 02 2A ? 1? 40 F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
    // [5] Relaxed 2-STP tail tolerating scheduler changes around the canary load
    "? ? ? A9 ? ? ? A9 "
    "FD ?3 00 91 FF ? ? D1 5? D0 3B D5 ? ? ? ? F? 03 02 2A ? ? ? F9 "
    "F? 03 01 2A F? 03 00 AA ? D5 BB 72",
};
inline constexpr std::size_t kClientUpdatePatternCount =
    sizeof(kClientUpdatePatterns) / sizeof(kClientUpdatePatterns[0]);

// ClientInstance::getLocalPlayer() const (slot 31: 0x09b7f610 in 26.60, 0x09b7f6d0 in 26.62).
// Preserves `94` on the final `BL LocalPlayer::tryGetFromEntity` so it does not collide
// with ClientInstance::getCameraTargetActor() (slot 41 @ 0x09b8659c / 0x09b8665c, `95`).
inline constexpr const char* kGetLocalPlayerPatterns[] = {
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 95 "
    "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 94",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "A0 00 00 36 ? ? ? 91 21 00 80 52 ? ? ? 94 02 00 00 14 E0 03 1F AA",
};
inline constexpr std::size_t kGetLocalPlayerPatternCount =
    sizeof(kGetLocalPlayerPatterns) / sizeof(kGetLocalPlayerPatterns[0]);

// ClientInstance::getRegion() (slot 30: 0x09b7f57c in 26.60, 0x09b7f63c in 26.62).
// Locks mLocalPlayer WeakRef (+0x240) -> Actor::tryGetFromEntity -> CBZ X0 ->
// stack-canary check -> frame restore -> tail-call `B Actor::getDimensionBlockSource`.
inline constexpr const char* kGetRegionPatterns[] = {
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "A0 01 00 36 ? ? ? 91 21 00 80 52 ? ? ? 9? 20 01 00 B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 15",
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "? ? ? 36 ? ? ? 91 21 00 80 52 ? ? ? 9? ? ? ? B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 1?",
};
inline constexpr std::size_t kGetRegionPatternCount =
    sizeof(kGetRegionPatterns) / sizeof(kGetRegionPatterns[0]);

// BlockSource::isSolidBlockingBlock(BlockPos const&) (slot 54: 0x1037352c in 26.60,
// 0x10373c18 in 26.62). Unpacks `{pos.x, pos.y, pos.z}` from `[X1]` into `(W1, W2, W3)`
// and tail-calls `BlockSource::isSolidBlockingBlock(int, int, int)` at `vtable[55]`.
inline constexpr const char* kBlockSolidPatterns[] = {
    "? ? 40 F9 ? ? 40 B9 ? ? 40 29 ? ? ? F9 E1 03 08 2A ? 0? 1F D6",
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A",
    "? 00 40 F9 21 08 40 29 23 08 40 B9 ? ? ? F9 ? 0? 1F D6",
    "21 08 40 29 23 08 40 B9 ? 00 40 F9 ? ? ? F9 ? 0? 1F D6",
};
inline constexpr std::size_t kBlockSolidPatternCount =
    sizeof(kBlockSolidPatterns) / sizeof(kBlockSolidPatterns[0]);

// Exact Itanium C++ ABI typeinfo name for `ClientInstance` (`_ZTS14ClientInstance`).
inline constexpr const char kClientInstanceZts[] = "14ClientInstance";
inline constexpr std::size_t kClientInstanceZtsBytes = sizeof(kClientInstanceZts); // incl. NUL

// --- Pure read-only AArch64 instruction helpers ----------------------------

inline constexpr bool isLeadingLandingPad(std::uint32_t insn) noexcept {
    // BTI c (0xD503245F), BTI jc (0xD50324DF), PACIASP (0xD503233F), PACIBSP (0xD503237F)
    return insn == 0xD503245Fu || insn == 0xD50324DFu ||
           insn == 0xD503233Fu || insn == 0xD503237Fu;
}

inline constexpr bool isBareRetStub(std::uint32_t first, std::uint32_t second) noexcept {
    if (first == 0xD65F03C0u) return true; // RET
    if (isLeadingLandingPad(first) && second == 0xD65F03C0u) return true;
    // Also reject trivial 2-insn constant-bool/null getters (`MOV W0,#imm; RET`)
    if (((first & 0x7F80001Fu) == 0x52800000u || first == 0xAA1F03E0u) &&
        second == 0xD65F03C0u) {
        return true;
    }
    return false;
}

// Detects an active AArch64 inline-hook detour stub placed directly AT `entryAddr`
// (returning 20, 16, 12, 8, or 4 bytes; 0 if unhooked). Handles Scudo TBI `0xb4...`
// heap pointers and `X18` (GlossHook) as well as Dobby (`X17`) and ShadowHook (`X16`).
template <typename ReadWordFn>
inline std::size_t detectDetourStubAtEntry(std::uintptr_t entryAddr,
                                           ReadWordFn&& readWord) noexcept {
    if (entryAddr < 0x10000u || (entryAddr & 3u) != 0u) return 0u;
    auto plausibleTarget = [](std::uint64_t dest) noexcept -> bool {
        const std::uint64_t u = dest & 0x00FFFFFFFFFFFFFFULL;
        return u >= 0x10000ULL && (u & 0x00FF000000000000ULL) == 0ULL && (u & 3ULL) == 0ULL;
    };
    auto isJumpReg = [](std::uint32_t w, unsigned rt) noexcept -> bool {
        return rt <= 28u && (w == (0xD61F0000u | (rt << 5)) || w == (0xD65F0000u | (rt << 5)));
    };
    auto isSignedSpSave = [](std::uint32_t w) noexcept -> bool {
        return (w & 0xFFE003E0u) == 0xA90003E0u || (w & 0xFFE003E0u) == 0x6D0003E0u ||
               (w & 0xFFE003E0u) == 0xAD0003E0u || (w & 0xFFC003E0u) == 0xF90003E0u ||
               (w & 0xFFC003E0u) == 0xFD0003E0u;
    };

    std::uint32_t w[5]{};
    if (!readWord(entryAddr, w[0]) || !readWord(entryAddr + 4u, w[1])) return 0u;
    const bool have4 = readWord(entryAddr + 8u, w[2]) && readWord(entryAddr + 12u, w[3]);
    const bool have5 = have4 && readWord(entryAddr + 16u, w[4]);

    // 16 B: `LDR Xt, #8; BR/RET Xt; .quad target` (GlossHook X18, Dobby X17, ShadowHook X16)
    if (have4 && (w[0] & 0xFFFFFFE0u) == 0x58000040u && isJumpReg(w[1], w[0] & 0x1Fu)) {
        const std::uint64_t dest =
            static_cast<std::uint64_t>(w[2]) | (static_cast<std::uint64_t>(w[3]) << 32);
        if (plausibleTarget(dest)) return 16u;
    }
    // 20 B: `MOVZ Xt,#imm0; MOVK Xt,#imm1,LSL#16; MOVK #32; MOVK #48; BR/RET Xt`
    if (have5 && (w[0] & 0xFFE00000u) == 0xD2800000u) {
        const unsigned rt = w[0] & 0x1Fu;
        if ((w[1] & 0xFFE0001Fu) == (0xF2A00000u | rt) &&
            (w[2] & 0xFFE0001Fu) == (0xF2C00000u | rt) &&
            (w[3] & 0xFFE0001Fu) == (0xF2E00000u | rt) &&
            isJumpReg(w[4], rt)) {
            const std::uint64_t dest =
                (static_cast<std::uint64_t>((w[0] >> 5) & 0xFFFFu)) |
                (static_cast<std::uint64_t>((w[1] >> 5) & 0xFFFFu) << 16) |
                (static_cast<std::uint64_t>((w[2] >> 5) & 0xFFFFu) << 32) |
                (static_cast<std::uint64_t>((w[3] >> 5) & 0xFFFFu) << 48);
            if (plausibleTarget(dest)) return 20u;
        }
    }
    // 20 B: `LDR Xt, #12; BR/RET Xt; NOP/BRK/UDF; .quad target`
    if (have5 && (w[0] & 0xFFFFFFE0u) == 0x58000060u && isJumpReg(w[1], w[0] & 0x1Fu) &&
        (w[2] == 0xD503201Fu || w[2] == 0u || (w[2] & 0xFFE0001Fu) == 0xD4200000u)) {
        const std::uint64_t dest =
            static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
        if (plausibleTarget(dest)) return 20u;
    }
    // 20 B: GlossHook Jump128 (`STP X1,X0,[SP,#-0x10]; LDR X0,#8; BR X0; .quad target`)
    if (have5 && w[0] == 0xA93F03E1u && w[1] == 0x58000040u && isJumpReg(w[2], 0u)) {
        const std::uint64_t dest =
            static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
        if (plausibleTarget(dest)) return 20u;
    }
    // 12 B: `ADRP Xt, page; ADD/LDR Xt, Xt, #off; BR/RET Xt`
    if (have4 && (w[0] & 0x9F000000u) == 0x90000000u) {
        const unsigned rt = w[0] & 0x1Fu;
        const std::uint32_t regPair = (rt << 5) | rt;
        if (((w[1] & 0xFF8003FFu) == (0x91000000u | regPair) ||
             (w[1] & 0xFFC003FFu) == (0xF9400000u | regPair)) &&
            isJumpReg(w[2], rt)) {
            return 12u;
        }
    }
    // 8 B: `ADRP Xt, page; BR/RET Xt` or `LDR Xt, #imm; BR/RET Xt`
    if (((w[0] & 0x9F000000u) == 0x90000000u || (w[0] & 0xFF000000u) == 0x58000000u) &&
        isJumpReg(w[1], w[0] & 0x1Fu)) {
        return 8u;
    }
    // 4 B: `B imm26` displacing a single frame-opening instruction before `[SP, #+off]`
    if ((w[0] & 0xFC000000u) == 0x14000000u && (w[0] & 0x03FFFFFFu) != 0u &&
        isSignedSpSave(w[1])) {
        return 4u;
    }
    return 0u;
}

// Verifies read-only that `fnAddr` has the exact prologue/parameter fingerprint of
// `ClientInstance::update(bool isInitFinished, bool allowGameUpdate)` (or 1-bool
// `update(bool)` when `requireSecondBool` is false), even if bytes `+0..+19` were
// already replaced by another mod's detour stub.
// Rejects bare `RET` stubs, `X8` sret functions, `X3`/`W3` >=4-arg functions, and
// 64-bit pointer `X1`/`X2` functions (`frameUpdate`, `startSubClientLateJoin`,
// `setupClientGame`, `getRegion`, `getLocalPlayer`, `requestLeaveGame`).
template <typename ReadWordFn>
inline bool verifyClientUpdateFunction(std::uintptr_t fnAddr,
                                       bool requireSecondBool,
                                       ReadWordFn&& readWord,
                                       std::size_t* existingStubBytesOut = nullptr) noexcept {
    if (existingStubBytesOut) *existingStubBytesOut = 0u;
    if (fnAddr < 0x10000u || (fnAddr & 3u) != 0u) return false;

    const std::size_t stubBytes = detectDetourStubAtEntry(fnAddr, readWord);
    if (stubBytes == 0u) {
        std::uint32_t w0 = 0, w1 = 0;
        if (!readWord(fnAddr, w0) || !readWord(fnAddr + 4u, w1)) return false;
        if (isBareRetStub(w0, w1)) return false;
    }

    bool sawLargeSubSp = false;
    bool sawSaveX0 = false;
    bool sawSaveW1 = false;
    bool sawSaveW2 = false;

    // Scan from after any entry detour stub through the opening basic block (up to +0x60).
    for (std::size_t off = stubBytes; off < 0x60u; off += 4u) {
        std::uint32_t w = 0;
        if (!readWord(fnAddr + off, w)) return false;

        // Stop at the first call or conditional branch ending the entry block.
        if ((w & 0xFC000000u) == 0x94000000u || // BL
            (w & 0xFFFFFC1Fu) == 0xD63F0000u || // BLR
            (w & 0xFF000010u) == 0x54000000u || // B.cond
            (w & 0x7E000000u) == 0x34000000u || // CBZ/CBNZ
            (w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ
            break;
        }
        // Early return or tail-call -> far too small to be ClientInstance::update.
        if (w == 0xD65F03C0u || (w & 0xFC000000u) == 0x14000000u ||
            (w & 0xFFFFFC1Fu) == 0xD61F0000u) {
            return false;
        }

        // Reject indirect-result (`MOV Xd, X8`), 64-bit pointer `X1`/`X2` saves,
        // and >=4-arg (`X3`/`W3`) functions.
        if ((w & 0xFFFFFFE0u) == 0xAA0803E0u || // MOV Xd, X8 (sret)
            (w & 0xFFFFFFE0u) == 0xAA0103E0u || // MOV Xd, X1 (ptr/ref arg1, e.g. frameUpdate)
            (w & 0xFFFFFFE0u) == 0xAA0203E0u || // MOV Xd, X2 (ptr/ref arg2, e.g. setupClientGame)
            (w & 0xFFFFFFE0u) == 0xAA0303E0u || // MOV Xd, X3 (startSubClientLateJoin)
            (w & 0xFFFFFFE0u) == 0x2A0303E0u || // MOV Wd, W3 (4-arg method)
            (w & 0xFFFFFFE0u) == 0xF9400060u) { // LDR Xt, [X3] (unique_ptr arg3)
            return false;
        }

        // 64-bit `SUB SP, SP, #imm12{, LSL #12}` — ClientInstance::update allocates 0x4c0 B.
        if ((w & 0xFF8003FFu) == 0xD10003FFu) {
            const std::uint32_t imm12 = (w >> 10) & 0xFFFu;
            const bool lsl12 = ((w >> 22) & 1u) != 0u;
            const std::uint32_t bytes = lsl12 ? (imm12 << 12) : imm12;
            if (bytes >= 0x180u) sawLargeSubSp = true;
            continue;
        }

        const unsigned rd = w & 0x1Fu;
        const bool calleeSaved = (rd >= 19u && rd <= 28u);
        if (calleeSaved && (w & 0xFFFFFFE0u) == 0xAA0003E0u) sawSaveX0 = true; // MOV Xd, X0
        if (calleeSaved && (w & 0xFFFFFFE0u) == 0x2A0103E0u) sawSaveW1 = true; // MOV Wd, W1
        if (calleeSaved && (w & 0xFFFFFFE0u) == 0x2A0203E0u) sawSaveW2 = true; // MOV Wd, W2
    }

    const bool ok = sawLargeSubSp && sawSaveX0 && sawSaveW1 &&
                    (!requireSecondBool || sawSaveW2);
    if (ok && existingStubBytesOut) *existingStubBytesOut = stubBytes;
    return ok;
}

struct VtableUpdateResolution {
    std::uintptr_t address{0};
    std::size_t slot{kDefaultClientUpdateSlot};
    std::size_t existingStubBytes{0};
    bool ok{false};
};

// Resolves `ClientInstance::update` directly from a primary `ClientInstance` vtable
// address-point (`_ZTV14ClientInstance + 16`), anchored to `getRegion` (slot 30) and
// `getLocalPlayer` (slot 31) so future slot insertions/removals in `IClientInstance`
// are tracked automatically. Refuses cleanly on any ambiguity.
template <typename ReadSlotFn, typename ReadWordFn, typename IsCodePtrFn>
inline VtableUpdateResolution resolveClientUpdateFromVtable(
    std::uintptr_t knownGetRegionFn,
    std::uintptr_t knownGetLocalPlayerFn,
    ReadSlotFn&& readSlot,
    ReadWordFn&& readWord,
    IsCodePtrFn&& isCodePtr,
    std::uintptr_t knownUpdateFn = 0) noexcept {
    VtableUpdateResolution out{};

    // When all three independently resolved signatures are available, use
    // their actual vtable relationship instead of assuming a fixed distance.
    // 26.70's audited table has only one entry between update and region.
    // Require the adjacent region/player pair and a unique update pointer;
    // no guessed slot becomes callable if these anchors are missing.
    if (knownUpdateFn && knownGetRegionFn && knownGetLocalPlayerFn) {
        std::size_t regionCount = 0, playerCount = 0, updateCount = 0;
        std::size_t regionSlot = 0, playerSlot = 0, updateSlot = 0;
        for (std::size_t slot = 0; slot < 64; ++slot) {
            std::uintptr_t fn = 0;
            if (!readSlot(slot, fn)) continue;
            if (fn == knownGetRegionFn) { ++regionCount; regionSlot = slot; }
            if (fn == knownGetLocalPlayerFn) { ++playerCount; playerSlot = slot; }
            if (fn == knownUpdateFn) { ++updateCount; updateSlot = slot; }
        }
        if (regionCount == 1 && playerCount == 1 && updateCount == 1 &&
            playerSlot == regionSlot + 1 && updateSlot < regionSlot &&
            regionSlot - updateSlot <= 8 && isCodePtr(knownUpdateFn)) {
            std::size_t stub = 0;
            if (verifyClientUpdateFunction(knownUpdateFn, true, readWord, &stub))
                return VtableUpdateResolution{knownUpdateFn, updateSlot, stub, true};
        }
        // Fully available but conflicting anchors must not fall back to a
        // different plausible-looking function in the same vtable.
        return out;
    }

    std::size_t anchorRegionSlot = kDefaultGetRegionSlot;
    for (std::size_t s = 16; s < 56; ++s) {
        std::uintptr_t fn = 0;
        if (!readSlot(s, fn) || fn == 0) continue;
        if (knownGetRegionFn != 0 && fn == knownGetRegionFn) {
            anchorRegionSlot = s;
            break;
        }
        if (knownGetLocalPlayerFn != 0 && fn == knownGetLocalPlayerFn && s > 0u) {
            anchorRegionSlot = s - 1u;
            break;
        }
    }
    if (anchorRegionSlot <= kUpdateToRegionSlotDelta) return out;
    const std::size_t expected = anchorRegionSlot - kUpdateToRegionSlotDelta; // 24 on 26.60/26.62

    // Pass 0: 2-bool `update(bool, bool)` (1.26.60 / 1.26.62+ exact ABI).
    // Pass 1: 1-bool `update(bool)` fallback only if Pass 0 found nothing.
    for (int pass = 0; pass < 2; ++pass) {
        const bool requireSecondBool = (pass == 0);
        const std::size_t radius = (pass == 0) ? 3u : 2u;

        // Prefer the exact expected slot first if it verifies cleanly.
        if (pass == 0) {
            std::uintptr_t fn = 0;
            std::size_t stub = 0;
            if (readSlot(expected, fn) && isCodePtr(fn) &&
                verifyClientUpdateFunction(fn, true, readWord, &stub)) {
                out.address = fn;
                out.slot = expected;
                out.existingStubBytes = stub;
                out.ok = true;
                return out;
            }
        }

        const std::size_t lo = expected > radius ? (expected - radius) : 2u;
        const std::size_t hi = expected + radius;
        std::size_t hits = 0;
        VtableUpdateResolution single{};
        for (std::size_t s = lo; s <= hi && s < anchorRegionSlot; ++s) {
            std::uintptr_t fn = 0;
            std::size_t stub = 0;
            if (!readSlot(s, fn) || !isCodePtr(fn)) continue;
            if (fn == knownGetRegionFn || fn == knownGetLocalPlayerFn) continue;
            if (verifyClientUpdateFunction(fn, requireSecondBool, readWord, &stub)) {
                ++hits;
                single = VtableUpdateResolution{fn, s, stub, true};
            }
        }
        if (hits == 1u) return single;
    }
    return out;
}

// Decodes `LDR Xd, [X0, #uimm12*8]`.
inline constexpr bool decodeLdrXFromX0(std::uint32_t insn, std::uint32_t& rdOut,
                                       std::size_t& byteOffsetOut) noexcept {
    if ((insn & 0xFFC003E0u) != 0xF9400000u) return false;
    rdOut = insn & 0x1Fu;
    byteOffsetOut = static_cast<std::size_t>((insn >> 10) & 0xFFFu) * 8u;
    return true;
}

struct ActorStateVectorProbe {
    std::size_t offset{kDefaultActorStateVectorOffset};
    int getPosSlot{-1};
    int confirmSlot{-1};
    bool autoDetected{false};
    bool crossConfirmed{false};
};

// Inspects an Actor / LocalPlayer primary vtable using safe read-only probes
// to determine the exact `Actor::mStateVectorComponent` byte offset on 1.26.60+.
//   ReadSlotFn: `(std::size_t slotIndex, std::uintptr_t& fnAddrOut) -> bool`
//   ReadWordFn: `(std::uintptr_t codeAddr, std::uint32_t& wordOut) -> bool`
// Never invokes any virtual function. Falls back to `kDefaultActorStateVectorOffset`
// (0x228) if the vtable cannot be inspected.
template <typename ReadSlotFn, typename ReadWordFn>
inline ActorStateVectorProbe decodeActorStateVectorOffset(
    std::size_t maxSlots, ReadSlotFn&& readSlot, ReadWordFn&& readWord) noexcept {
    ActorStateVectorProbe result{};
    constexpr std::size_t kMinOffset = 0x80u;
    constexpr std::size_t kMaxOffset = 0x800u;
    constexpr std::size_t kMaxCands = 8;

    struct Cand {
        std::size_t offset{0};
        int slot{-1};
        bool isHfaVec3{false}; // `ldr xN,[x0,#off]; ldp s0,s1,[xN]; ldr s2,[xN,#8]; ret`
    };
    Cand posCands[kMaxCands]{};
    std::size_t posCount = 0;

    struct Confirm {
        std::size_t offset{0};
        int slot{-1};
    };
    Confirm confirms[kMaxCands * 2]{};
    std::size_t confirmCount = 0;

    const std::size_t limit = maxSlots < 96u ? maxSlots : 96u;
    for (std::size_t slot = 0; slot < limit; ++slot) {
        std::uintptr_t fn = 0;
        if (!readSlot(slot, fn) || fn < 0x10000u || (fn & 3u) != 0u) continue;

        std::uint32_t w[8]{};
        if (!readWord(fn, w[0]) || !readWord(fn + 4u, w[1])) continue;
        std::size_t k = 0;
        if (isLeadingLandingPad(w[0])) {
            k = 1;
            if (!readWord(fn + 8u, w[2])) continue;
        }

        std::uint32_t rd = 0;
        std::size_t off = 0;
        if (!decodeLdrXFromX0(w[k], rd, off) || off < kMinOffset || off > kMaxOffset) {
            continue;
        }

        bool have4 = true;
        for (std::size_t j = k + 1; j < k + 4; ++j) {
            if (j >= 2 && !readWord(fn + j * 4u, w[j])) {
                have4 = false;
                break;
            }
        }

        // Shape 1 (26.60 & 26.62 verified slot 13 `getFiringPos`):
        //   LDR Xd, [X0, #off]; LDP S0, S1, [Xd]; LDR S2, [Xd, #8]; RET
        if (have4 && rd != 31u &&
            w[k + 1] == (0x2D400400u | (rd << 5)) &&
            w[k + 2] == (0xBD400802u | (rd << 5)) &&
            w[k + 3] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), true};
            }
            continue;
        }

        // Shape 1b (`LDR S2,[Xd,#8]` before `LDP S0,S1,[Xd]`):
        if (have4 && rd != 31u &&
            w[k + 1] == (0xBD400802u | (rd << 5)) &&
            w[k + 2] == (0x2D400400u | (rd << 5)) &&
            w[k + 3] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), true};
            }
            continue;
        }

        // Shape 2 (`LDR X0, [X0, #off]; RET`), accepted only when cross-confirmed.
        if (rd == 0u && w[k + 1] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), false};
            }
            continue;
        }

        // Companion A (`LDR Xd, [X0, #off]; ADD X0, Xd, #0x0C|#0x18; RET`):
        if (k + 2 < 8 && readWord(fn + (k + 2) * 4u, w[k + 2]) &&
            w[k + 2] == 0xD65F03C0u && (w[k + 1] & 0xFFC003FFu) == (0x91000000u | (rd << 5))) {
            const std::uint32_t addImm = (w[k + 1] >> 10) & 0xFFFu;
            if ((addImm == 0x0Cu || addImm == 0x18u) && confirmCount < kMaxCands * 2) {
                confirms[confirmCount++] = {off, static_cast<int>(slot)};
            }
            continue;
        }

        // Companion B (26.60 & 26.62 verified slot 23 `lerpMotion(Vec3 const&)`):
        //   `LDR Xd, [X0, #off]` + `STR Wt,[Xd,#0x20]` + `STR Xt/STP Wt,[Xd,#0x18]` + `RET`.
        bool touchDeltaXY = false;
        bool touchDeltaZ = false;
        bool sawRet = false;
        for (std::size_t j = k + 1; j < k + 6 && j < 8; ++j) {
            if (!readWord(fn + j * 4u, w[j])) break;
            const std::uint32_t ins = w[j];
            if (ins == 0xD65F03C0u) {
                sawRet = true;
                break;
            }
            if ((ins & 0xFFFFFFE0u) == (0xF9000C00u | (rd << 5))) touchDeltaXY = true;
            if ((ins & 0xFFFF83E0u) == (0x29030000u | (rd << 5))) touchDeltaXY = true;
            if ((ins & 0xFFFFFFE0u) == (0xB9002000u | (rd << 5))) touchDeltaZ = true;
        }
        if (sawRet && touchDeltaXY && touchDeltaZ && confirmCount < kMaxCands * 2) {
            confirms[confirmCount++] = {off, static_cast<int>(slot)};
        }
    }

    for (int pass = 0; pass < 2; ++pass) {
        const bool wantHfa = (pass == 0);
        for (std::size_t i = 0; i < posCount; ++i) {
            if (posCands[i].isHfaVec3 != wantHfa) continue;
            for (std::size_t c = 0; c < confirmCount; ++c) {
                if (confirms[c].offset == posCands[i].offset) {
                    result.offset = posCands[i].offset;
                    result.getPosSlot = posCands[i].slot;
                    result.confirmSlot = confirms[c].slot;
                    result.autoDetected = true;
                    result.crossConfirmed = true;
                    return result;
                }
            }
        }
    }

    std::size_t hfaHits = 0;
    std::size_t lastHfa = 0;
    for (std::size_t i = 0; i < posCount; ++i) {
        if (posCands[i].isHfaVec3) {
            ++hfaHits;
            lastHfa = i;
        }
    }
    if (hfaHits == 1) {
        result.offset = posCands[lastHfa].offset;
        result.getPosSlot = posCands[lastHfa].slot;
        result.autoDetected = true;
        result.crossConfirmed = false;
        return result;
    }

    return result;
}

// Decodes the `BlockSource` vtable slot index referenced by a
// `BlockSource::isSolidBlockingBlock(BlockPos const&)` forwarding thunk.
template <typename ReadWordFn>
inline std::size_t decodeBlockSolidThunkSlot(std::uintptr_t thunkAddr,
                                             ReadWordFn&& readWord,
                                             bool* decodedOut = nullptr) noexcept {
    if (decodedOut) *decodedOut = false;
    if (thunkAddr < 0x10000u || (thunkAddr & 3u) != 0u) return kDefaultBlockSolidVtableSlot;

    int vtableReg = -1;
    for (std::size_t i = 0; i < 8; ++i) {
        std::uint32_t w = 0;
        if (!readWord(thunkAddr + i * 4u, w)) break;
        if ((w & 0xFFFFFFE0u) == 0xF9400000u) {
            vtableReg = static_cast<int>(w & 0x1Fu);
            continue;
        }
        if (vtableReg >= 0 &&
            (w & 0xFFC003E0u) == (0xF9400000u | (static_cast<std::uint32_t>(vtableReg) << 5))) {
            const std::size_t slot = static_cast<std::size_t>((w >> 10) & 0xFFFu);
            if (slot > 0u && slot < 256u) {
                if (decodedOut) *decodedOut = true;
                return slot;
            }
        }
        if ((w & 0xFFFFFC1Fu) == 0xD61F0000u || w == 0xD65F03C0u) break;
    }
    return kDefaultBlockSolidVtableSlot;
}

struct ClientSlotBinding {
    std::size_t regionSlot{kDefaultGetRegionSlot};
    std::size_t playerSlot{kDefaultGetLocalPlayerSlot};
    bool regionSlotSafe{false};
    bool playerSlotSafe{false};
    bool shiftedFromDefault{false};
};

// Verifies and adapts the `[getRegion, getLocalPlayer]` adjacent slot pair against
// a live `ClientInstance` vtable without making any speculative calls.
template <typename ReadSlotFn, typename ReadWordFn, typename IsCodePtrFn>
inline ClientSlotBinding resolveClientVtablePair(
    std::uintptr_t knownGetRegionFn,
    std::uintptr_t knownGetLocalPlayerFn,
    ReadSlotFn&& readSlot,
    ReadWordFn&& readWord,
    IsCodePtrFn&& isCodePtr) noexcept {
    ClientSlotBinding out{};

    auto slotCallableNonStub = [&](std::size_t slot, std::uintptr_t& fnOut) noexcept -> bool {
        fnOut = 0;
        if (!readSlot(slot, fnOut) || !isCodePtr(fnOut)) return false;
        std::uint32_t w0 = 0, w1 = 0;
        if (!readWord(fnOut, w0) || !readWord(fnOut + 4u, w1)) return false;
        return !isBareRetStub(w0, w1);
    };

    int foundRegion = -1;
    int foundPlayer = -1;
    if (knownGetRegionFn != 0 || knownGetLocalPlayerFn != 0) {
        for (std::size_t s = 16; s < 64; ++s) {
            std::uintptr_t fn = 0;
            if (!readSlot(s, fn) || fn == 0) continue;
            if (knownGetRegionFn != 0 && fn == knownGetRegionFn && foundRegion < 0) {
                foundRegion = static_cast<int>(s);
            }
            if (knownGetLocalPlayerFn != 0 && fn == knownGetLocalPlayerFn && foundPlayer < 0) {
                foundPlayer = static_cast<int>(s);
            }
        }
    }

    if (foundPlayer > 0) {
        out.playerSlot = static_cast<std::size_t>(foundPlayer);
        out.playerSlotSafe = true;
        const std::size_t candRegion =
            (foundRegion >= 0) ? static_cast<std::size_t>(foundRegion)
                               : static_cast<std::size_t>(foundPlayer - 1);
        std::uintptr_t rfn = 0;
        if (slotCallableNonStub(candRegion, rfn) && rfn != knownGetLocalPlayerFn) {
            out.regionSlot = candRegion;
            out.regionSlotSafe = true;
        }
    } else if (foundRegion >= 0) {
        out.regionSlot = static_cast<std::size_t>(foundRegion);
        out.regionSlotSafe = true;
        const std::size_t candPlayer = static_cast<std::size_t>(foundRegion + 1);
        std::uintptr_t pfn = 0;
        if (slotCallableNonStub(candPlayer, pfn) && pfn != knownGetRegionFn) {
            out.playerSlot = candPlayer;
            out.playerSlotSafe = true;
        }
    } else {
        std::uintptr_t rfn = 0, pfn = 0;
        const bool rOk = slotCallableNonStub(kDefaultGetRegionSlot, rfn);
        const bool pOk = slotCallableNonStub(kDefaultGetLocalPlayerSlot, pfn);
        if (pOk && pfn != knownGetRegionFn) {
            out.playerSlot = kDefaultGetLocalPlayerSlot;
            out.playerSlotSafe = true;
        }
        if (rOk && rfn != pfn && rfn != knownGetLocalPlayerFn) {
            out.regionSlot = kDefaultGetRegionSlot;
            out.regionSlotSafe = true;
        }
    }

    out.shiftedFromDefault = (out.regionSlot != kDefaultGetRegionSlot) ||
                             (out.playerSlot != kDefaultGetLocalPlayerSlot);
    return out;
}

// Validates a candidate `BlockSource*` returned by `getRegion()` before binding it
// for world raycasts: non-null, distinct from `player` and `client`, readable vtable,
// and live code pointers at slot 2 (`getBlock`) and `solidVtableSlot` (`isSolidBlockingBlock`).
template <typename ReadPtrFn, typename IsCodePtrFn>
inline bool validateRegionForBlockSolid(const void* region,
                                        const void* player,
                                        const void* client,
                                        std::size_t solidVtableSlot,
                                        ReadPtrFn&& readPtr,
                                        IsCodePtrFn&& isCodePtr) noexcept {
    if (region == nullptr) return false;
    auto stripTopByte = [](const void* p) noexcept -> std::uintptr_t {
        const auto v = reinterpret_cast<std::uintptr_t>(p);
#if defined(__aarch64__)
        return v & 0x00FFFFFFFFFFFFFFULL;
#else
        return v;
#endif
    };
    const std::uintptr_t regionUntagged = stripTopByte(region);
    if (regionUntagged < 0x10000u ||
        regionUntagged == stripTopByte(player) ||
        regionUntagged == stripTopByte(client)) {
        return false;
    }
    const auto regionAddr = reinterpret_cast<std::uintptr_t>(region);
    std::uintptr_t vtable = 0;
    if (!readPtr(regionAddr, vtable)) return false;
    const std::uintptr_t vtableUntagged =
        stripTopByte(reinterpret_cast<const void*>(vtable));
    if (vtableUntagged < 0x10000u || (vtableUntagged & (sizeof(void*) - 1u)) != 0u) {
        return false;
    }
    std::uintptr_t getBlockFn = 0;
    std::uintptr_t solidImplFn = 0;
    if (!readPtr(vtable + 2u * sizeof(void*), getBlockFn) || !isCodePtr(getBlockFn)) {
        return false;
    }
    if (!readPtr(vtable + solidVtableSlot * sizeof(void*), solidImplFn) ||
        !isCodePtr(solidImplFn)) {
        return false;
    }
    return true;
}

} // namespace sprbedrock::bedrock::newer2660
