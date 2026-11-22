// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// AArch64 function-entry normalizer for signature-scanned prologues.
//
// Prologue signatures that match callee-saved `STP Xt1, Xt2, [SP, ...]` runs
// can land one or more instructions past the true function entry in two cases:
//
//   1. Unhooked compiler variation: the build prepended `SUB SP, SP, #imm`, a
//      SIMD `STP Dt1, Dt2, [SP, #-imm]!`, an extra GPR `STP`, `PACIASP`/`PACIBSP`,
//      or scheduled a non-branching instruction between the frame opener and the
//      matched callee-save pair.
//
//   2. Already-hooked entry (e.g. LeviLauncher's own overlay or another preload
//      mod already hooked `ClientInstance::update` via `pl::memory::hook` /
//      `GlossHook` before SPZR scanned `libminecraftpe.so`): the first 16 bytes
//      (or 4 bytes for a near-branch hook) at `+0x00` were replaced by a detour
//      stub (`LDR X16/X17/X18, #8; BR/RET Xn; .quad dest`, `MOVZ/MOVK/MOVK/BR`,
//      etc.), leaving surviving signed-offset saves such as
//      `STP X22, X21, [SP, #0x40]; STP X20, X19, [SP, #0x50]; MOV X29, SP` at
//      `+0x10` where the anchor fallback finds them. Rewinding across that
//      verified detour stub recovers the exact original function entry `+0x00`
//      so `pl::memory::hook` / `GlossHook` can chain cleanly onto the existing
//      hook instead of hooking mid-prologue or failing closed.
//
// In AAPCS64 there is no red zone above SP, so a function can NEVER begin with
// a positive signed-offset store `[SP, #+imm]`. Any candidate whose preceding
// instructions form neither a valid frame opener nor a verified function-head
// detour stub fails closed to protect game stability.

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::arm64 {

constexpr std::uint32_t kNopInsn = 0xD503201Fu;
constexpr std::uint32_t kPaciasp = 0xD503233Fu;
constexpr std::uint32_t kPacibsp = 0xD503237Fu;
constexpr std::uint32_t kBtiC    = 0xD503245Fu;
constexpr std::uint32_t kBtiJ    = 0xD503249Fu;
constexpr std::uint32_t kBtiJc   = 0xD50324DFu;

inline bool isPacSp(std::uint32_t insn) noexcept {
    return insn == kPaciasp || insn == kPacibsp;
}

inline bool isBtiLandingPad(std::uint32_t insn) noexcept {
    return insn == kBtiC || insn == kBtiJ || insn == kBtiJc;
}

// SUB SP, SP, #imm12{, LSL #12}  (64-bit)
inline bool isSubSpImm(std::uint32_t insn) noexcept {
    if ((insn & 0xFF8003FFu) != 0xD10003FFu) return false;
    const std::uint32_t imm12 = (insn >> 10) & 0xFFFu;
    return imm12 != 0u;
}

// Positive byte magnitude of a negative pre-index frame-opening SP store, or 0.
//   STP Xt1, Xt2, [SP, #-imm]!   (scale 8)
//   STP Dt1, Dt2, [SP, #-imm]!   (scale 8)
//   STP Qt1, Qt2, [SP, #-imm]!   (scale 16)
//   STR Xt,       [SP, #-imm]!   (simm9, bytes)
//   STR Dt,       [SP, #-imm]!   (simm9, bytes)
inline std::uint32_t frameOpeningSpBytes(std::uint32_t insn) noexcept {
    const auto negImm7 = [](std::uint32_t w, std::uint32_t scale) noexcept -> std::uint32_t {
        const std::int32_t raw = static_cast<std::int32_t>((w >> 15) & 0x7Fu) - 128;
        return raw < 0 ? static_cast<std::uint32_t>(-raw) * scale : 0u;
    };
    if ((insn & 0xFFE003E0u) == 0xA9A003E0u) return negImm7(insn, 8u);  // STP X, X
    if ((insn & 0xFFE003E0u) == 0x6DA003E0u) return negImm7(insn, 8u);  // STP D, D
    if ((insn & 0xFFE003E0u) == 0xADA003E0u) return negImm7(insn, 16u); // STP Q, Q
    if ((insn & 0xFFF00FE0u) == 0xF8100FE0u ||                          // STR X
        (insn & 0xFFF00FE0u) == 0xFC100FE0u) {                          // STR D
        const std::int32_t raw = static_cast<std::int32_t>((insn >> 12) & 0x1FFu) - 512;
        return raw < 0 ? static_cast<std::uint32_t>(-raw) : 0u;
    }
    return 0u;
}

inline bool isFrameOpeningSpStore(std::uint32_t insn) noexcept {
    return frameOpeningSpBytes(insn) != 0u;
}

// Decodes a non-negative signed/unsigned-offset callee save into an already-opened
// SP frame, writing the byte offset above SP into `byteOffsetOut`.
inline bool decodeSignedOffsetSpStore(std::uint32_t insn,
                                      std::uint32_t& byteOffsetOut) noexcept {
    if ((insn & 0xFFE003E0u) == 0xA90003E0u || // STP X, X, [SP, #+imm]
        (insn & 0xFFE003E0u) == 0x6D0003E0u) { // STP D, D, [SP, #+imm]
        byteOffsetOut = ((insn >> 15) & 0x3Fu) * 8u;
        return true;
    }
    if ((insn & 0xFFE003E0u) == 0xAD0003E0u) { // STP Q, Q, [SP, #+imm]
        byteOffsetOut = ((insn >> 15) & 0x3Fu) * 16u;
        return true;
    }
    if ((insn & 0xFFC003E0u) == 0xF90003E0u || // STR X, [SP, #+imm]
        (insn & 0xFFC003E0u) == 0xFD0003E0u) { // STR D, [SP, #+imm]
        byteOffsetOut = ((insn >> 10) & 0xFFFu) * 8u;
        return true;
    }
    if ((insn & 0xFFC003E0u) == 0x3D8003E0u) { // STR Q, [SP, #+imm]
        byteOffsetOut = ((insn >> 10) & 0xFFFu) * 16u;
        return true;
    }
    return false;
}

inline bool isSignedOffsetSpStore(std::uint32_t insn) noexcept {
    std::uint32_t unused = 0;
    return decodeSignedOffsetSpStore(insn, unused);
}

// `ADD X29, SP, #imm` / `MOV X29, SP` — the frame-pointer setup that follows the
// callee-save run in a Clang frame-record prologue.
inline bool isFramePointerSetup(std::uint32_t insn) noexcept {
    return (insn & 0xFFC003FFu) == 0x910003FDu;
}

// Valid 4-byte-aligned AArch64 userspace branch target.
// Android 14+ Scudo allocates heap blocks with TBI top byte `0xb4` (bits [63:56]),
// and GlossHook (`libpreloader.so`) places its executable detour stubs in Scudo
// memory (e.g. `0xb4000073aae8cff0`). Strip the top TBI byte before range-checking,
// while still requiring bits [55:48] == 0 so kernel VAs (`0xffff...` -> `0x00ff...`)
// and arbitrary non-pointer words remain strictly rejected.
inline bool isPlausibleDetourTarget(std::uint64_t target) noexcept {
    const std::uint64_t untagged = target & 0x00FFFFFFFFFFFFFFULL;
    if (untagged < 0x10000ULL) return false;
    if ((untagged & 0x00FF000000000000ULL) != 0ULL) return false;
    if ((untagged & 0x3ULL) != 0ULL) return false;
    return true;
}

// Unconditional register jump ending a detour stub: `BR Xt` or `RET Xt` (GlossHook
// JumpRet / ShadowHook BTI jump). Excludes FP (X29), LR (X30, so ordinary `RET`
// 0xD65F03C0 never matches), and XZR (X31).
inline bool isDetourJumpReg(std::uint32_t insn, unsigned rt) noexcept {
    if (rt > 28u) return false;
    return insn == (0xD61F0000u | (rt << 5)) || // BR  Xt
           insn == (0xD65F0000u | (rt << 5));   // RET Xt (Xt != X29/X30)
}

// Matches a 16-byte literal absolute jump stub `[LDR Xt, #8; BR|RET Xt; lo; hi]`
// (GlossHook, Dobby, ShadowHook, And64InlineHook, Frida, Substrate, SPZR).
inline bool isLiteralAbsJump16(std::uint32_t w0, std::uint32_t w1,
                               std::uint32_t w2, std::uint32_t w3) noexcept {
    if ((w0 & 0xFFFFFFE0u) != 0x58000040u) return false; // LDR Xt, #8
    const unsigned rt = w0 & 0x1Fu;
    if (!isDetourJumpReg(w1, rt)) return false;
    const std::uint64_t dest =
        static_cast<std::uint64_t>(w2) | (static_cast<std::uint64_t>(w3) << 32);
    return isPlausibleDetourTarget(dest);
}

// Matches a 16-byte immediate absolute jump `[MOVZ Xt,#h0; MOVK #h1,LSL#16;
// MOVK #h2,LSL#32; BR|RET Xt]` (48-bit userspace address without literal pool).
inline bool isMovkAbsJump16(std::uint32_t w0, std::uint32_t w1,
                            std::uint32_t w2, std::uint32_t w3) noexcept {
    if ((w0 & 0xFFE00000u) != 0xD2800000u) return false; // MOVZ Xt, #h0
    const unsigned rt = w0 & 0x1Fu;
    if ((w1 & 0xFFE0001Fu) != (0xF2A00000u | rt)) return false; // MOVK LSL #16
    if ((w2 & 0xFFE0001Fu) != (0xF2C00000u | rt)) return false; // MOVK LSL #32
    if (!isDetourJumpReg(w3, rt)) return false;
    const std::uint64_t h0 = (w0 >> 5) & 0xFFFFu;
    const std::uint64_t h1 = (w1 >> 5) & 0xFFFFu;
    const std::uint64_t h2 = (w2 >> 5) & 0xFFFFu;
    return isPlausibleDetourTarget(h0 | (h1 << 16) | (h2 << 32));
}

inline bool isStubPadWord(std::uint32_t insn) noexcept {
    return insn == kNopInsn || insn == 0x00000000u ||
           (insn & 0xFFE0001Fu) == 0xD4200000u; // NOP, UDF #0, BRK #imm
}

inline bool isAdrpJump3(std::uint32_t w0, std::uint32_t w1, std::uint32_t w2) noexcept {
    if ((w0 & 0x9F000000u) != 0x90000000u) return false; // ADRP Xt, page
    const unsigned rt = w0 & 0x1Fu;
    if (!isDetourJumpReg(w2, rt)) return false;
    const std::uint32_t rnRt = (rt << 5) | rt;
    const bool addImm = (w1 & 0xFFC003FFu) == (0x91000000u | rnRt); // ADD Xt, Xt, #imm
    const bool ldrImm = (w1 & 0xFFC003FFu) == (0xF9400000u | rnRt); // LDR Xt, [Xt, #imm]
    return addImm || ldrImm;
}

inline bool isUnconditionalB(std::uint32_t insn) noexcept {
    return (insn & 0xFC000000u) == 0x14000000u && (insn & 0x03FFFFFFu) != 0u;
}

// Instructions that can NEVER be scheduled inside the opening callee-save run of
// a single function (branches, calls, returns, traps, epilogue restores).
inline bool isPrologueBarrier(std::uint32_t insn) noexcept {
    if (insn == 0u) return true;
    if ((insn & 0x7C000000u) == 0x14000000u) return true; // B / BL
    if ((insn & 0xFF000010u) == 0x54000000u) return true; // B.cond
    if ((insn & 0x7E000000u) == 0x34000000u) return true; // CBZ / CBNZ
    if ((insn & 0x7E000000u) == 0x36000000u) return true; // TBZ / TBNZ
    if ((insn & 0xFE000000u) == 0xD6000000u) return true; // BR / BLR / RET / ERET
    if ((insn & 0xFF000000u) == 0xD4000000u) return true; // SVC / HVC / SMC / BRK / HLT
    if ((insn & 0xFFC00000u) == 0xA9400000u) return true; // LDP X (signed offset)
    if ((insn & 0xFFC00000u) == 0xA8C00000u) return true; // LDP X (post-index)
    if ((insn & 0xFFC00000u) == 0x6D400000u) return true; // LDP D (signed offset)
    if ((insn & 0xFFC00000u) == 0x6CC00000u) return true; // LDP D (post-index)
    if ((insn & 0xFF8003FFu) == 0x910003FFu &&            // ADD SP, SP, #imm (imm != 0)
        ((insn >> 10) & 0xFFFu) != 0u) return true;
    return false;
}

// Detects a recognized AArch64 inline-hook detour stub occupying
// `[firstSurviving - stubBytes, firstSurviving)`. Returns the stub byte length
// (4, 8, 12, 16, or 20), or 0 if no detour stub ends at `firstSurviving`.
template <typename ReadWordFn>
inline std::size_t detectDetourStubBefore(std::uintptr_t firstSurviving,
                                          std::uint32_t firstSpOffsetBytes,
                                          ReadWordFn&& readWord) noexcept {
    auto readN = [&](std::size_t n, std::uint32_t* out) noexcept -> bool {
        const std::size_t bytes = n * 4u;
        if (firstSurviving < bytes + 0x10000u) return false;
        const std::uintptr_t base = firstSurviving - bytes;
        for (std::size_t i = 0; i < n; ++i) {
            if (!readWord(base + i * 4u, out[i])) return false;
        }
        return true;
    };

    // 16-byte stubs (checked first: standard ARM64 detour size across GlossHook,
    // preloader-android, Dobby, ShadowHook, And64InlineHook, Frida, and SPZR).
    std::uint32_t w[5]{};
    if (readN(4, w)) {
        if (isLiteralAbsJump16(w[0], w[1], w[2], w[3])) return 16u;
        if (isMovkAbsJump16(w[0], w[1], w[2], w[3])) return 16u;
        if (isAdrpJump3(w[0], w[1], w[2]) && isStubPadWord(w[3])) return 16u;
        if (isUnconditionalB(w[0]) && isStubPadWord(w[1]) &&
            isStubPadWord(w[2]) && isStubPadWord(w[3])) return 16u;
    }

    // 20-byte stubs: 64-bit MOVZ+3xMOVK+BR/RET or GlossHook Jump128 head.
    if (readN(5, w)) {
        if ((w[0] & 0xFFE00000u) == 0xD2800000u) {
            const unsigned rt = w[0] & 0x1Fu;
            if ((w[1] & 0xFFE0001Fu) == (0xF2A00000u | rt) &&
                (w[2] & 0xFFE0001Fu) == (0xF2C00000u | rt) &&
                (w[3] & 0xFFE0001Fu) == (0xF2E00000u | rt) &&
                isDetourJumpReg(w[4], rt)) {
                const std::uint64_t dest =
                    (static_cast<std::uint64_t>((w[0] >> 5) & 0xFFFFu)) |
                    (static_cast<std::uint64_t>((w[1] >> 5) & 0xFFFFu) << 16) |
                    (static_cast<std::uint64_t>((w[2] >> 5) & 0xFFFFu) << 32) |
                    (static_cast<std::uint64_t>((w[3] >> 5) & 0xFFFFu) << 48);
                if (isPlausibleDetourTarget(dest)) return 20u;
            }
        }
        // 20-byte 8-byte-aligned literal jump: ldr Xt,#12; br|ret Xt; pad; dest_lo; dest_hi
        if ((w[0] & 0xFFFFFFE0u) == 0x58000060u &&
            isDetourJumpReg(w[1], w[0] & 0x1Fu) &&
            isStubPadWord(w[2])) {
            const std::uint64_t dest =
                static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
            if (isPlausibleDetourTarget(dest)) return 20u;
        }
        // GlossHook MakeArm64AbsoluteJump128: stp x1,x0,[sp,#-0x10]; ldr x0,#8; br x0; dest
        if (w[0] == 0xA93F03E1u && isLiteralAbsJump16(w[1], w[2], w[3], w[4])) {
            return 20u;
        }
    }

    // 12-byte ADRP + ADD/LDR + BR/RET island jump.
    if (readN(3, w) && isAdrpJump3(w[0], w[1], w[2])) return 12u;

    // 8-byte GlossHook Jump32: ADRP Xt, dest; BR/RET Xt.
    if (readN(2, w) && (w[0] & 0x9F000000u) == 0x90000000u &&
        isDetourJumpReg(w[1], w[0] & 0x1Fu)) {
        return 8u;
    }

    // 4-byte near-island `B imm26` (GlossHook is_4_byte_hook / ShadowHook island).
    // Only a single opening instruction was displaced (either `SUB SP` before
    // `[SP, #0]` or `STP [SP, #-N]!` before `[SP, #0x10]`), so require offset <= 0x10
    // to prevent an in-function `B` ahead of a cold block from ever matching.
    if (firstSpOffsetBytes <= 0x10u && readN(1, w) && isUnconditionalB(w[0])) {
        return 4u;
    }

    return 0u;
}

// Detects a recognized AArch64 inline-hook detour stub placed AT `entryAddr`
// (bytes `[entryAddr, entryAddr + n)`). Returns the stub byte length
// (4, 8, 12, 16, or 20), or 0 when `entryAddr` looks like a real function head.
// Needed for vtable-resolved entries (`ClientInstance::update`): a hook already
// installed at `+0x00` destroys the opening `STR D8`/`STP` words, so the plain
// prologue signature cannot match even though the function is unchanged.
template <typename ReadWordFn>
inline std::size_t detectDetourStubAtEntry(std::uintptr_t entryAddr,
                                           ReadWordFn&& readWord) noexcept {
    if (entryAddr < 0x10000u || (entryAddr & 0x3u) != 0u) return 0u;

    auto readN = [&](std::size_t n, std::uint32_t* out) noexcept -> bool {
        for (std::size_t i = 0; i < n; ++i) {
            if (!readWord(entryAddr + i * 4u, out[i])) return false;
        }
        return true;
    };

    std::uint32_t w[5]{};
    if (readN(5, w)) {
        if (isMovkAbsJump16(w[0], w[1], w[2], w[3]) && isDetourJumpReg(w[4], w[0] & 0x1Fu)) {
            const std::uint64_t dest =
                (static_cast<std::uint64_t>((w[0] >> 5) & 0xFFFFu)) |
                (static_cast<std::uint64_t>((w[1] >> 5) & 0xFFFFu) << 16) |
                (static_cast<std::uint64_t>((w[2] >> 5) & 0xFFFFu) << 32) |
                (static_cast<std::uint64_t>((w[3] >> 5) & 0xFFFFu) << 48);
            if (isPlausibleDetourTarget(dest)) return 20u;
        }
        if ((w[0] & 0xFFFFFFE0u) == 0x58000060u && // LDR Xt, #12
            isDetourJumpReg(w[1], w[0] & 0x1Fu) && isStubPadWord(w[2])) {
            const std::uint64_t dest =
                static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
            if (isPlausibleDetourTarget(dest)) return 20u;
        }
        if (w[0] == 0xA93F03E1u && w[1] == 0x58000040u && isDetourJumpReg(w[2], 0u)) {
            const std::uint64_t dest =
                static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
            if (isPlausibleDetourTarget(dest)) return 20u;
        }
    }

    if (readN(4, w)) {
        if (isLiteralAbsJump16(w[0], w[1], w[2], w[3])) return 16u;
        if (isAdrpJump3(w[0], w[1], w[2]) && isStubPadWord(w[3])) return 16u;
        if (isUnconditionalB(w[0]) && isStubPadWord(w[1]) && isStubPadWord(w[2]) &&
            isStubPadWord(w[3])) {
            return 16u;
        }
    }

    if (readN(3, w) && isAdrpJump3(w[0], w[1], w[2])) return 12u;

    if (readN(2, w)) {
        if ((w[0] & 0x9F000000u) == 0x90000000u && isDetourJumpReg(w[1], w[0] & 0x1Fu)) {
            return 8u;
        }
    }

    // 4-byte near `B imm26` is only a hook when the displaced head was itself the
    // function's first `SUB SP`/pre-index store; otherwise it is an ordinary in-function
    // branch, so require the *next* word to look like a surviving frame opener.
    if (readN(2, w) && isUnconditionalB(w[0]) &&
        (isFrameOpeningSpStore(w[1]) || isSubSpImm(w[1]) || isPacSp(w[1]) ||
         isBtiLandingPad(w[1]) || isSignedOffsetSpStore(w[1]))) {
        return 4u;
    }
    return 0u;
}

struct EntryCheck {
    bool ok{false};
    std::uintptr_t entry{0};
    std::size_t rewoundBytes{0};
    std::size_t existingStubBytes{0}; // non-zero when `entry` already holds a detour stub
    const char* note{"unrecognized"};
};

// `readWord(addr, out)` reads a little-endian 32-bit AArch64 instruction safely
// and returns false if `addr` is unreadable.
template <typename ReadWordFn>
inline EntryCheck normalizeFunctionEntry(std::uintptr_t matched,
                                         ReadWordFn&& readWord,
                                         std::size_t maxBackSteps = 16) noexcept {
    EntryCheck out{};
    if (matched < 0x10000u || (matched & 0x3u) != 0u) {
        out.note = "misaligned-or-null";
        return out;
    }

    std::uint32_t first = 0;
    if (!readWord(matched, first)) {
        out.note = "unreadable-entry";
        return out;
    }

    auto includeLeadingPac = [&](std::uintptr_t addr) noexcept -> std::uintptr_t {
        if (addr >= 4u) {
            std::uint32_t prev = 0;
            if (readWord(addr - 4u, prev) && isPacSp(prev)) {
                return addr - 4u;
            }
        }
        return addr;
    };

    if (isPacSp(first)) {
        out.ok = true;
        out.entry = matched;
        out.note = "pac-entry";
        return out;
    }

    if (isFrameOpeningSpStore(first)) {
        const std::uintptr_t entry = includeLeadingPac(matched);
        out.ok = true;
        out.entry = entry;
        out.rewoundBytes = static_cast<std::size_t>(matched - entry);
        out.note = (entry == matched) ? "preindex-entry" : "rewound-to-pac";
        return out;
    }

    if (isSubSpImm(first)) {
        std::uintptr_t cur = matched;
        if (cur >= 4u) {
            std::uint32_t prev = 0;
            if (readWord(cur - 4u, prev) && isSubSpImm(prev)) cur -= 4u;
        }
        const std::uintptr_t entry = includeLeadingPac(cur);
        out.ok = true;
        out.entry = entry;
        out.rewoundBytes = static_cast<std::size_t>(matched - entry);
        out.note = (entry == matched) ? "sub-sp-entry" : "rewound-sub-sp";
        return out;
    }

    std::uint32_t firstOffset = 0;
    if (decodeSignedOffsetSpStore(first, firstOffset)) {
        std::uintptr_t cur = matched;
        std::uint32_t earliestOffset = firstOffset;
        std::uint32_t maxOffset = firstOffset;
        // Look ahead one word in case `matched` is e.g. [SP,#0x40] followed by [SP,#0x50].
        std::uint32_t nextWord = 0;
        std::uint32_t nextOffset = 0;
        if (readWord(matched + 4u, nextWord) &&
            decodeSignedOffsetSpStore(nextWord, nextOffset)) {
            maxOffset = std::max(maxOffset, nextOffset);
        }

        for (std::size_t step = 0; step < maxBackSteps && cur >= 4u; ++step) {
            const std::uintptr_t prevAddr = cur - 4u;
            std::uint32_t prev = 0;
            if (!readWord(prevAddr, prev)) {
                out.note = "unreadable-rewind";
                return out;
            }
            std::uint32_t prevOffset = 0;
            if (decodeSignedOffsetSpStore(prev, prevOffset)) {
                cur = prevAddr;
                earliestOffset = prevOffset;
                maxOffset = std::max(maxOffset, prevOffset);
                continue;
            }
            if (isFrameOpeningSpStore(prev)) {
                const std::uintptr_t entry = includeLeadingPac(prevAddr);
                out.ok = true;
                out.entry = entry;
                out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                out.note = "rewound-to-preindex";
                return out;
            }
            if (isSubSpImm(prev)) {
                std::uintptr_t subAddr = prevAddr;
                if (subAddr >= 4u) {
                    std::uint32_t prev2 = 0;
                    if (readWord(subAddr - 4u, prev2) && isSubSpImm(prev2)) subAddr -= 4u;
                }
                const std::uintptr_t entry = includeLeadingPac(subAddr);
                out.ok = true;
                out.entry = entry;
                out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                out.note = "rewound-to-sub-sp";
                return out;
            }

            // Preceding instruction is not a contiguous SP save/opener.
            // Case A: another mod or launcher preloader already installed an
            // inline-hook detour stub covering the head of this prologue.
            const std::size_t stubBytes =
                detectDetourStubBefore(cur, earliestOffset, readWord);
            if (stubBytes != 0u) {
                const std::uintptr_t stubEntry = cur - stubBytes;
                // Guard against chaining onto a broken mid-prologue hook: the
                // instruction immediately before `stubEntry` must NOT belong to
                // an already-started SP/PAC prologue.
                if (stubEntry >= 4u) {
                    std::uint32_t beforeStub = 0;
                    if (readWord(stubEntry - 4u, beforeStub) &&
                        (isSignedOffsetSpStore(beforeStub) ||
                         isFrameOpeningSpStore(beforeStub) ||
                         isSubSpImm(beforeStub) ||
                         isPacSp(beforeStub))) {
                        out.note = "mid-prologue-detour";
                        return out;
                    }
                }
                out.ok = true;
                out.entry = stubEntry;
                out.rewoundBytes = static_cast<std::size_t>(matched - stubEntry);
                out.existingStubBytes = stubBytes;
                out.note = "rewound-to-existing-hook";
                return out;
            }

            // Case B: compiler post-RA scheduler interleaved a non-branching
            // register instruction inside the callee-save sequence. Scan back a
            // bounded distance without crossing any control-flow or epilogue word.
            if (!isPrologueBarrier(prev)) {
                std::uintptr_t scan = prevAddr;
                for (std::size_t extra = 0; extra < 8u && scan >= 4u; ++extra) {
                    scan -= 4u;
                    std::uint32_t w = 0;
                    if (!readWord(scan, w) || isPrologueBarrier(w)) break;
                    std::uint32_t wOff = 0;
                    if (decodeSignedOffsetSpStore(w, wOff)) {
                        maxOffset = std::max(maxOffset, wOff);
                        continue;
                    }
                    const std::uint32_t opened = frameOpeningSpBytes(w);
                    if (opened != 0u && opened >= maxOffset + 8u) {
                        const std::uintptr_t entry = includeLeadingPac(scan);
                        out.ok = true;
                        out.entry = entry;
                        out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                        out.note = "rewound-scheduled-prologue";
                        return out;
                    }
                    if (isSubSpImm(w)) {
                        if (scan >= 4u) {
                            std::uint32_t w2 = 0;
                            if (readWord(scan - 4u, w2) && isSubSpImm(w2)) scan -= 4u;
                        }
                        const std::uintptr_t entry = includeLeadingPac(scan);
                        out.ok = true;
                        out.entry = entry;
                        out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                        out.note = "rewound-scheduled-prologue";
                        return out;
                    }
                }
            }

            // Case C: 1.26.60+ Clang 19 `ClientInstance::update(bool, bool)` prologue.
            // The saved `x0` is the frame pointer itself (`MOV X29, SP` followed by
            // `SUB SP, SP, #0x4c0`), so the surviving GPR store-pair run after a
            // pre-existing 4 B..20 B detour stub has NO contiguous frame opener ahead
            // of it — the opener was the displaced `STR D8, [SP, #-0x70]!` word. Verify
            // the stub, require the word after it to be `MOV/ADD X29, SP`, and demand a
            // genuine `SUB SP, SP, #imm` after that pair before rewinding to the stub.
            {
                const std::size_t stubBytes =
                    detectDetourStubAtEntry(cur - 16u,
                                            readWord); // only 16/20 B displace the opener
                if ((stubBytes == 16u || stubBytes == 20u) && cur - 16u >= 0x10000u) {
                    const std::uintptr_t stubEntry = cur - 16u;
                    std::uint32_t beforeStub = 0;
                    const bool safeBeforeStub =
                        stubEntry < 4u ||
                        (readWord(stubEntry - 4u, beforeStub) &&
                         !isSignedOffsetSpStore(beforeStub) &&
                         !isFrameOpeningSpStore(beforeStub) && !isSubSpImm(beforeStub) &&
                         !isPacSp(beforeStub) && !isPrologueBarrier(beforeStub));
                    if (safeBeforeStub) {
                        std::size_t probe = matched;
                        bool sawFramePointerSetup = false;
                        for (std::size_t k = 0; k < 10u; ++k, probe += 4u) {
                            std::uint32_t w = 0;
                            if (!readWord(probe, w) || isPrologueBarrier(w)) break;
                            if (isFramePointerSetup(w)) {
                                sawFramePointerSetup = true;
                                continue;
                            }
                            if (sawFramePointerSetup && isSubSpImm(w)) {
                                out.ok = true;
                                out.entry = stubEntry;
                                out.rewoundBytes =
                                    static_cast<std::size_t>(matched - stubEntry);
                                out.existingStubBytes = stubBytes;
                                out.note = "rewound-to-existing-hook-0frame";
                                return out;
                            }
                        }
                    }
                }
            }

            out.note = "mid-prologue-without-opener";
            return out;
        }
        out.note = "rewind-limit-exceeded";
        return out;
    }

    // Non-SP-store entry (e.g. BTI, ADRP, CBZ): accept at matched address.
    out.ok = true;
    out.entry = matched;
    out.note = "direct-entry";
    return out;
}

} // namespace sprbedrock::arm64
