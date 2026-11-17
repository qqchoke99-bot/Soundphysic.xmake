#pragma once

// AArch64 function-entry normalizer for signature-scanned prologues.
//
// Prologue signatures that match callee-saved `STP Xt1, Xt2, [SP, ...]` runs
// can land one or more instructions past the true function entry when a build
// prepends `SUB SP, SP, #imm`, a SIMD `STP Dt1, Dt2, [SP, #-imm]!`, an extra
// GPR `STP`, or `PACIASP`/`PACIBSP`. Hooking after SP has already been
// adjusted or LR has already been signed corrupts SP/LR when the trampoline
// returns through the target's epilogue.
//
// In AAPCS64 there is no red zone above SP, so a function can NEVER begin with
// a positive signed-offset store `[SP, #+imm]`: whenever the matched word is a
// signed-offset SP save, the true frame opener sits strictly earlier in the
// same prologue. Conversely, a negative pre-index `STP [SP, #-imm]!` opens the
// stack frame itself (optionally preceded by `PACIASP`/`PACIBSP`). `BTI c/jc`
// is intentionally left intact ahead of the hook when present so indirect `BLR`
// callers on BTI-guarded pages still land on a valid landing pad.

#include <cstddef>
#include <cstdint>

namespace sprbedrock::arm64 {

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

// Negative pre-index frame-opening pair/single save onto SP:
//   STP Xt1, Xt2, [SP, #-imm]!   (opc=10, V=0, pre-idx, imm7 < 0, Rn=SP)
//   STP Dt1, Dt2, [SP, #-imm]!   (opc=01, V=1, pre-idx, imm7 < 0, Rn=SP)
//   STP Qt1, Qt2, [SP, #-imm]!   (opc=10, V=1, pre-idx, imm7 < 0, Rn=SP)
//   STR Xt,       [SP, #-imm]!   (size=11, V=0, pre-idx, imm9 < 0, Rn=SP)
//   STR Dt,       [SP, #-imm]!   (size=11, V=1, pre-idx, imm9 < 0, Rn=SP)
inline bool isFrameOpeningSpStore(std::uint32_t insn) noexcept {
    if ((insn & 0xFFE003E0u) == 0xA9A003E0u) return true; // STP X, X, [SP, #-imm]!
    if ((insn & 0xFFE003E0u) == 0x6DA003E0u) return true; // STP D, D, [SP, #-imm]!
    if ((insn & 0xFFE003E0u) == 0xADA003E0u) return true; // STP Q, Q, [SP, #-imm]!
    if ((insn & 0xFFF00FE0u) == 0xF8100FE0u) return true; // STR X, [SP, #-imm]!
    if ((insn & 0xFFF00FE0u) == 0xFC100FE0u) return true; // STR D, [SP, #-imm]!
    return false;
}

// Non-negative signed-offset save into an already-opened SP frame:
//   STP Xt1, Xt2, [SP, #+imm]
//   STP Dt1, Dt2, [SP, #+imm]
//   STP Qt1, Qt2, [SP, #+imm]
//   STR Xt,       [SP, #+imm]
//   STR Dt,       [SP, #+imm]
//   STR Qt,       [SP, #+imm]
inline bool isSignedOffsetSpStore(std::uint32_t insn) noexcept {
    if ((insn & 0xFFE003E0u) == 0xA90003E0u) return true; // STP X, X, [SP, #+imm]
    if ((insn & 0xFFE003E0u) == 0x6D0003E0u) return true; // STP D, D, [SP, #+imm]
    if ((insn & 0xFFE003E0u) == 0xAD0003E0u) return true; // STP Q, Q, [SP, #+imm]
    if ((insn & 0xFFC003E0u) == 0xF90003E0u) return true; // STR X, [SP, #+imm]
    if ((insn & 0xFFC003E0u) == 0xFD0003E0u) return true; // STR D, [SP, #+imm]
    if ((insn & 0xFFC003E0u) == 0x3D8003E0u) return true; // STR Q, [SP, #+imm]
    return false;
}

struct EntryCheck {
    bool ok{false};
    std::uintptr_t entry{0};
    std::size_t rewoundBytes{0};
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

    if (isSignedOffsetSpStore(first)) {
        std::uintptr_t cur = matched;
        for (std::size_t step = 0; step < maxBackSteps && cur >= 4u; ++step) {
            cur -= 4u;
            std::uint32_t prev = 0;
            if (!readWord(cur, prev)) {
                out.note = "unreadable-rewind";
                return out;
            }
            if (isSignedOffsetSpStore(prev)) continue;
            if (isFrameOpeningSpStore(prev)) {
                const std::uintptr_t entry = includeLeadingPac(cur);
                out.ok = true;
                out.entry = entry;
                out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                out.note = "rewound-to-preindex";
                return out;
            }
            if (isSubSpImm(prev)) {
                if (cur >= 4u) {
                    std::uint32_t prev2 = 0;
                    if (readWord(cur - 4u, prev2) && isSubSpImm(prev2)) cur -= 4u;
                }
                const std::uintptr_t entry = includeLeadingPac(cur);
                out.ok = true;
                out.entry = entry;
                out.rewoundBytes = static_cast<std::size_t>(matched - entry);
                out.note = "rewound-to-sub-sp";
                return out;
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
