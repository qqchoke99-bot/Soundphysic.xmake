#pragma once

// Bedrock 1.26.60+ ("Newer Support") AArch64 signatures, verified offsets, and
// forward-compatible runtime vtable/instruction verifiers.
//
// Ground-truth verified against Minecraft Bedrock 1.26.60 Android arm64-v8a:
//   * libminecraftpe.so (342,231,392 B, SHA-256 4e7f97ec...763e3a7c4, NDK Clang 19.0.1,
//     16 KiB PT_LOAD alignment)
//   * libfmod.so (1,179,776 B, Build ID 4b8a6d0f35523701689a1db408d649a9, 18/18 SPZR
//     exports and 216 B FMOD_DSP_DESCRIPTION ABI identical)
//
// Verified 1.26.60 shifts relative to 1.26.52 (OG):
//   1. ClientInstance::update(bool) @ RVA 0x09b6ed98: 5 callee-saved STP pairs +
//      `MRS X23, TPIDR_EL0` (`57 D0 3B D5`, was X25 `59` with 6 pairs in 1.26.52).
//   2. ClientInstance primary vtable (0x1388fe70) shifted by -1 slot:
//        - slot 30 (+0xF0) = ClientInstance::getRegion()       @ RVA 0x09b7f57c
//        - slot 31 (+0xF8) = ClientInstance::getLocalPlayer()  @ RVA 0x09b7f610
//        - slot 32 (+0x100)= void stub (`RET`)                 @ RVA 0x09b7f680
//   3. Actor::mStateVectorComponent shifted +0x20 from +0x208 to +0x228:
//        - Actor/LocalPlayer vtable slot 13 (+0x68) @ RVA 0x0fd8e62c:
//            `ldr x8, [x0, #0x228]; ldp s0, s1, [x8]; ldr s2, [x8, #8]; ret`
//        - Actor/LocalPlayer vtable slot 23 (+0xb8) @ RVA 0x0fd9b858:
//            `ldr x8, [x0, #0x228]; ... str w9, [x8, #0x20]; str x10, [x8, #0x18]; ret`
//        - StateVectorComponent::mPos remains 3x IEEE-754 float (12 B) at +0x00,
//          mPosPrev at +0x0C, mPosDelta at +0x18.
//   4. BlockSource::isSolidBlockingBlock(BlockPos const&) @ RVA 0x1037352c (hits == 1):
//        forwards `(this, pos.x, pos.y, pos.z)` to BlockSource primary vtable
//        (0x13d6dcd0) slot 55 (+0x1B8) @ RVA 0x103734cc -> Block::isSolidBlockingBlock.
//
// Zero-crash 26.60+ forward-compatibility guarantees:
//   * Every signature table requires exact uniqueness (`hits == 1`); ambiguity refuses.
//   * ClientInstance::update patterns accept 8..4 store pairs and any callee-saved
//     TPIDR_EL0 register (x16..x31, `5? D0 3B D5`), plus generalized anchor fallback.
//   * ClientInstance getRegion/getLocalPlayer resolve both by direct signature and by
//     cross-checked `[slot - 1, slot]` vtable adjacency, rejecting self-aliasing and
//     bare `RET` stubs so getRegion can NEVER return LocalPlayer* on future slot shifts.
//   * Actor::mStateVectorComponent is auto-decoded read-only from live LocalPlayer
//     vtable instructions (`getPosition` + `setPosDelta`/`getPosPrev`), tracking future
//     Actor struct offset or vtable slot shifts automatically without speculative calls.
//   * BlockSource::isSolidBlockingBlock's target vtable slot is decoded read-only from
//     the matched thunk and checked on every live BlockSource vtable before binding.

#include <cstddef>
#include <cstdint>

namespace sprbedrock::bedrock::newer2660 {

inline constexpr std::size_t kDefaultGetRegionSlot = 30;
inline constexpr std::size_t kDefaultGetLocalPlayerSlot = 31;
inline constexpr std::size_t kDefaultActorStateVectorOffset = 0x228;
inline constexpr std::size_t kDefaultBlockSolidVtableSlot = 55; // +0x1B8

// Ordered strictly LONGEST store-pair prefix (8) -> SHORTEST (4) so a shorter
// variant never suffix-matches +4 bytes inside a longer prologue, followed by
// arm64::normalizeFunctionEntry() to rewind over any leading SUB SP / PACIASP
// or pre-existing launcher/mod detour stub.
inline constexpr const char* kClientUpdatePatterns[] = {
    // 8 store pairs (26.60+ forward compatibility)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 7 store pairs
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 6 store pairs
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 5 store pairs — exact verified 1.26.60 primary (@ RVA 0x09b6ed98, hits == 1)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 57 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 5 store pairs — register-agnostic TPIDR_EL0 (also verified hits == 1 on 1.26.60)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 4 store pairs (26.60+ forward compatibility if Clang spills one fewer pair)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 5? D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
};
inline constexpr std::size_t kClientUpdatePatternCount =
    sizeof(kClientUpdatePatterns) / sizeof(kClientUpdatePatterns[0]);

// ClientInstance::getLocalPlayer() const (@ RVA 0x09b7f610, slot 31 in 1.26.60).
// Preserves `94` on the final `BL LocalPlayer::tryGetFromEntity` so it does not
// collide with ClientInstance::getCameraEntity() (slot 41 @ 0x09b8659c, which
// calls Actor::tryGetFromEntity via `95`).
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

// ClientInstance::getRegion() (@ RVA 0x09b7f57c, slot 30 in 1.26.60).
// Locks mLocalPlayer WeakRef -> Actor::tryGetFromEntity -> null check (`CBZ X0`) ->
// stack-canary check -> frame restore -> tail-call `B Actor::getDimensionBlockSource`.
inline constexpr const char* kGetRegionPatterns[] = {
    // Verified 1.26.60 primary (@ RVA 0x09b7f57c)
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "A0 01 00 36 ? ? ? 91 21 00 80 52 ? ? ? 9? 20 01 00 B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 15",
    // Forward-compatible tail-branch direction (`14`..`17`) and branch offset
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 5? D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 9? ? ? ? 91 ? ? ? 9? "
    "? ? ? 36 ? ? ? 91 21 00 80 52 ? ? ? 9? ? ? ? B4 "
    "? ? ? F9 ? ? ? F8 ? ? ? EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 ? ? ? 1?",
};
inline constexpr std::size_t kGetRegionPatternCount =
    sizeof(kGetRegionPatterns) / sizeof(kGetRegionPatterns[0]);

// BlockSource::isSolidBlockingBlock(BlockPos const&) (@ RVA 0x1037352c in 1.26.60).
// Unpacks `{pos.x, pos.y, pos.z}` from `[X1]` into `(W1, W2, W3)` and tail-calls
// `BlockSource::isSolidBlockingBlock(int, int, int)` through `this->vtable[#voff]`.
inline constexpr const char* kBlockSolidPatterns[] = {
    // Exact verified 1.26.60 schedule + trailing `BR Xn` (hits == 1 @ 0x1037352c)
    "? ? 40 F9 ? ? 40 B9 ? ? 40 29 ? ? ? F9 E1 03 08 2A ? 0? 1F D6",
    // Classic 5-instruction prefix (also hits == 1 @ 0x1037352c)
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A",
    // Alternative Clang schedule: `LDR Xv,[X0]; LDP W1,W2,[X1]; LDR W3,[X1,#8]; LDR Xfn,[Xv,#off]; BR Xfn`
    "? 00 40 F9 21 08 40 29 23 08 40 B9 ? ? ? F9 ? 0? 1F D6",
    // Alternative Clang schedule: `LDP W1,W2,[X1]; LDR W3,[X1,#8]; LDR Xv,[X0]; LDR Xfn,[Xv,#off]; BR Xfn`
    "21 08 40 29 23 08 40 B9 ? 00 40 F9 ? ? ? F9 ? 0? 1F D6",
};
inline constexpr std::size_t kBlockSolidPatternCount =
    sizeof(kBlockSolidPatterns) / sizeof(kBlockSolidPatterns[0]);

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

        // Read remaining words lazily only for functions starting with `LDR Xd, [X0, #off]`.
        bool have4 = true;
        for (std::size_t j = k + 1; j < k + 4; ++j) {
            if (j >= 2 && !readWord(fn + j * 4u, w[j])) {
                have4 = false;
                break;
            }
        }

        // Shape 1 (26.60+ primary, verified slot 13 @ 0x0fd8e62c):
        //   LDR Xd, [X0, #off]
        //   LDP S0, S1, [Xd]        (0x2D400400 | (rd << 5))
        //   LDR S2, [Xd, #8]        (0xBD400802 | (rd << 5))
        //   RET                     (0xD65F03C0)
        if (have4 && rd != 31u &&
            w[k + 1] == (0x2D400400u | (rd << 5)) &&
            w[k + 2] == (0xBD400802u | (rd << 5)) &&
            w[k + 3] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), true};
            }
            continue;
        }

        // Shape 1b (alternative instruction order: `LDR S2,[Xd,#8]` before `LDP S0,S1,[Xd]`):
        if (have4 && rd != 31u &&
            w[k + 1] == (0xBD400802u | (rd << 5)) &&
            w[k + 2] == (0x2D400400u | (rd << 5)) &&
            w[k + 3] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), true};
            }
            continue;
        }

        // Shape 2 (`Vec3 const& getPosition() const`: `LDR X0, [X0, #off]; RET`):
        // Accepted only when cross-confirmed by a companion `+0x0C` / `+0x18..+0x20` accessor.
        if (rd == 0u && w[k + 1] == 0xD65F03C0u) {
            if (posCount < kMaxCands) {
                posCands[posCount++] = {off, static_cast<int>(slot), false};
            }
            continue;
        }

        // Companion A (`getPosPrev()` / `getPosDelta()` ref):
        //   `LDR Xd, [X0, #off]; ADD X0, Xd, #0x0C (or #0x18); RET`
        if (k + 2 < 8 && readWord(fn + (k + 2) * 4u, w[k + 2]) &&
            w[k + 2] == 0xD65F03C0u && (w[k + 1] & 0xFFC003FFu) == (0x91000000u | (rd << 5))) {
            const std::uint32_t addImm = (w[k + 1] >> 10) & 0xFFFu;
            if ((addImm == 0x0Cu || addImm == 0x18u) && confirmCount < kMaxCands * 2) {
                confirms[confirmCount++] = {off, static_cast<int>(slot)};
            }
            continue;
        }

        // Companion B (`Actor::setPosDelta(Vec3 const&)`, verified slot 23 @ 0x0fd9b858):
        //   `LDR Xd, [X0, #off]` followed within 5 insns by `STR Wt,[Xd,#0x20]`,
        //   `STR Xt,[Xd,#0x18]` (or `STP Wt1,Wt2,[Xd,#0x18]`), and `RET`.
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
            // `STR Xt, [Xd, #0x18]` -> uimm12 = 3 -> 0xF9000C00 | (rd << 5)
            if ((ins & 0xFFFFFFE0u) == (0xF9000C00u | (rd << 5))) touchDeltaXY = true;
            // `STP Wt1, Wt2, [Xd, #0x18]` -> imm7 = 6 -> 0x29030000 | (rd << 5)
            if ((ins & 0xFFFF83E0u) == (0x29030000u | (rd << 5))) touchDeltaXY = true;
            // `STR Wt, [Xd, #0x20]` -> uimm12 = 8 -> 0xB9002000 | (rd << 5)
            if ((ins & 0xFFFFFFE0u) == (0xB9002000u | (rd << 5))) touchDeltaZ = true;
        }
        if (sawRet && touchDeltaXY && touchDeltaZ && confirmCount < kMaxCands * 2) {
            confirms[confirmCount++] = {off, static_cast<int>(slot)};
        }
    }

    // 1) Strongest match: cross-confirmed candidate (prefer HFA Vec3 `getPosition()`).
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

    // 2) Unique HFA Vec3 `ldp s0,s1,[xN]; ldr s2,[xN,#8]; ret` getter (unambiguous on Actor).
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
// Returns `kDefaultBlockSolidVtableSlot` (55 = +0x1B8) if unrecognized.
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
        // `LDR Xv, [X0]` (uimm12 == 0)
        if ((w & 0xFFFFFFE0u) == 0xF9400000u) {
            vtableReg = static_cast<int>(w & 0x1Fu);
            continue;
        }
        // `LDR Xfn, [Xv, #uimm12*8]`
        if (vtableReg >= 0 &&
            (w & 0xFFC003E0u) == (0xF9400000u | (static_cast<std::uint32_t>(vtableReg) << 5))) {
            const std::size_t slot = static_cast<std::size_t>((w >> 10) & 0xFFFu);
            if (slot > 0u && slot < 256u) {
                if (decodedOut) *decodedOut = true;
                return slot;
            }
        }
        // Stop at `BR Xn` or `RET`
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

// Verifies and (when a future 26.60+ update shifts ClientInstance's vtable) adapts
// the `[getRegion, getLocalPlayer]` adjacent slot pair against a live `ClientInstance`
// vtable without making any speculative calls.
//   * Guarantees `regionSlot` NEVER points to `knownGetLocalPlayerFn` (preventing the
//     1.26.52 -> 1.26.60 slot-31 type-confusion crash) and NEVER points to a bare `RET`.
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

    // Track paired vtable shift automatically if either signature landed in ClientInstance vtable.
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
        // Pure fallback: validate default 26.60 slots 30 & 31 are distinct non-stub functions.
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
// for world raycasts: must be non-null, distinct from `player` and `client`, carry a
// readable vtable, and hold a live executable code pointer at `solidVtableSlot`.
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
    // Check slot 2 (`getBlock`, +0x10) and `solidVtableSlot` (`isSolidBlockingBlock`, +0x1B8)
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
