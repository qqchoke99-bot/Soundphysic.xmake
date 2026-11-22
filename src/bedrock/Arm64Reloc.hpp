// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// AArch64 prologue relocation.
//
// Why this exists
// ---------------
// The previous hook engine only accepted a prologue whose first four instructions
// were position-independent and refused anything else. On the target device that
// refusal is exactly what stopped both the Bedrock hook and the FMOD wrapper
// detours:
//
//     hook: prologue at 0x71bc97bbc0 is not safely relocatable
//
// Real compiler output routinely starts with position-dependent instructions:
//
//     adrp  x8, page(got_slot)     ; PC-relative page
//     ldr   x8, [x8, #off]
//     stp   x29, x30, [sp, #-0x40]!
//     cbz   x1, .error             ; PC-relative branch
//
// So instead of refusing, we relocate: every PC-relative instruction is rewritten
// into an equivalent sequence that derives the same address from its own PC, and
// everything else is copied verbatim.
//
// Rewrites (each expands to 2..5 words):
//
//   ADR / ADRP          -> MOVZ/MOVK chain holding the absolute address
//   B                   -> ldr x17, #8 ; br x17 ; .quad target
//   BL                  -> adr x30, #20 ; ldr x17, #8 ; br x17 ; .quad target
//   LDR/LDRSW (literal) -> ldr Rt, #8 ; b .+16 ; .quad <value read from the image>
//   PRFM (literal)      -> nop (a prefetch hint with no architectural effect)
//   B.cond              -> inverted condition over the indirect jump
//   CBZ/CBNZ, TBZ/TBNZ  -> inverted test over the indirect jump
//
// x16/x17 are the AAPCS64 intra-procedure-call scratch registers, so clobbering one
// at a branch boundary is allowed by the ABI.
//
// Anything not fully understood is still refused, and the refusal carries a reason
// string so the mod log can name the offending instruction. Guessing at an encoding
// is how a hook silently corrupts a prologue.
//
// Pure arithmetic, no intrinsics: the host test suite compiles and exercises exactly
// the code the device runs.

#include "bedrock/Arm64Prologue.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sprbedrock::arm64 {

enum class Kind {
    Copy,          // position independent, copied verbatim
    Adr,           // ADR / ADRP
    Branch,        // B
    BranchLink,    // BL
    LiteralLoad,   // LDR/LDRSW (literal), general registers
    LiteralSimd,   // LDR (literal), SIMD/FP - refused
    CondBranch,    // B.cond
    CompareBranch, // CBZ / CBNZ
    TestBranch,    // TBZ / TBNZ
};

constexpr std::uint32_t kNop = 0xD503201Fu;
constexpr std::uint32_t kBrX17 = 0xD61F0220u;      // br x17
constexpr std::uint32_t kLdrX17Literal = 0x58000051u; // ldr x17, #8

constexpr std::uint32_t encodeAdr(unsigned rd, std::int64_t imm) {
    const auto immlo = static_cast<std::uint32_t>(imm & 0x3);
    const auto immhi = static_cast<std::uint32_t>((imm >> 2) & 0x7FFFF);
    return 0x10000000u | (immlo << 29) | (immhi << 5) | (rd & 0x1F);
}

constexpr std::uint32_t encodeAdrp(unsigned rd, std::int64_t immPages) {
    const auto immlo = static_cast<std::uint32_t>(immPages & 0x3);
    const auto immhi = static_cast<std::uint32_t>((immPages >> 2) & 0x7FFFF);
    return 0x90000000u | (immlo << 29) | (immhi << 5) | (rd & 0x1F);
}

constexpr std::uint32_t encodeB(std::int32_t immBytes) {
    return 0x14000000u | ((static_cast<std::uint32_t>(immBytes / 4)) & 0x3FFFFFF);
}

constexpr std::uint32_t encodeBl(std::int32_t immBytes) {
    return 0x94000000u | ((static_cast<std::uint32_t>(immBytes / 4)) & 0x3FFFFFF);
}

constexpr std::uint32_t encodeLdrLiteral(unsigned rt, std::int32_t immBytes, bool is64,
                                         bool signExtend = false) {
    const std::uint32_t opc = signExtend ? 0x98000000u : (is64 ? 0x58000000u : 0x18000000u);
    return opc | ((static_cast<std::uint32_t>(immBytes / 4) & 0x7FFFF) << 5) | (rt & 0x1F);
}

constexpr std::uint32_t encodeCbz(unsigned rt, std::int32_t immBytes, bool is64,
                                  bool notZero = false) {
    return 0x34000000u | (is64 ? 0x80000000u : 0u) | (notZero ? 0x01000000u : 0u) |
           ((static_cast<std::uint32_t>(immBytes / 4) & 0x7FFFF) << 5) | (rt & 0x1F);
}

constexpr std::uint32_t encodeTbz(unsigned rt, unsigned bit, std::int32_t immBytes,
                                  bool notZero = false) {
    return 0x36000000u | ((bit & 0x20u) ? 0x80000000u : 0u) |
           (notZero ? 0x01000000u : 0u) | ((bit & 0x1Fu) << 19) |
           ((static_cast<std::uint32_t>(immBytes / 4) & 0x3FFF) << 5) | (rt & 0x1F);
}

constexpr std::uint32_t encodeBCond(unsigned cond, std::int32_t immBytes) {
    return 0x54000000u | ((static_cast<std::uint32_t>(immBytes / 4) & 0x7FFFF) << 5) |
           (cond & 0xF);
}

// stp x29, x30, [sp, #-0x10]!  -- canonical frame setup, handy for test prologues.
constexpr std::uint32_t kStpFpLrPreIndex16 = 0xA9BF7BFDu;

inline std::int64_t signExtend(std::uint64_t value, unsigned bits) noexcept {
    const std::uint64_t signBit = 1ULL << (bits - 1);
    const std::uint64_t mask = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1);
    value &= mask;
    return static_cast<std::int64_t>((value ^ signBit) - signBit);
}

inline Kind classify(std::uint32_t insn) noexcept {
    if ((insn & 0x1F000000u) == 0x10000000u) return Kind::Adr;              // ADR/ADRP
    if ((insn & 0x7C000000u) == 0x14000000u)                                // B/BL
        return ((insn >> 31) & 1u) ? Kind::BranchLink : Kind::Branch;
    // The SIMD/FP literal test has to come first: LDR (literal) into a vector
    // register, 0x1C000000, also matches the general-register mask 0x3B000000, and
    // classifying it as a general load would read a literal into an FP register.
    if ((insn & 0x3F000000u) == 0x1C000000u) return Kind::LiteralSimd;      // LDR (SIMD)
    if ((insn & 0x3B000000u) == 0x18000000u) return Kind::LiteralLoad;      // LDR literal
    if ((insn & 0xFF000010u) == 0x54000000u) return Kind::CondBranch;       // B.cond
    if ((insn & 0x7E000000u) == 0x34000000u) return Kind::CompareBranch;    // CBZ/CBNZ
    if ((insn & 0x7E000000u) == 0x36000000u) return Kind::TestBranch;       // TBZ/TBNZ
    return Kind::Copy;
}

inline bool isPcRelative(std::uint32_t insn) noexcept {
    return classify(insn) != Kind::Copy;
}

namespace detail {

inline void emitMovAbs(std::vector<std::uint32_t>& out, unsigned rd, std::uint64_t value) {
    // MOVZ for the lowest halfword, MOVK for the rest. Trailing zero halfwords are
    // omitted: MOVZ #0 has already cleared them.
    int last = 0;
    for (int hw = 3; hw >= 0; --hw) {
        if (((value >> (hw * 16)) & 0xFFFFu) != 0) {
            last = hw;
            break;
        }
    }
    for (int hw = 0; hw <= last; ++hw) {
        const auto imm16 = static_cast<std::uint32_t>((value >> (hw * 16)) & 0xFFFFu);
        const std::uint32_t base = (hw == 0) ? 0xD2800000u : 0xF2800000u; // MOVZ / MOVK
        out.push_back(base | (static_cast<std::uint32_t>(hw) << 21) | (imm16 << 5) |
                      (rd & 0x1F));
    }
}

// Appends: ldr x17, #8 ; br x17 ; .quad target
// The literal must be 8-byte aligned, so the sequence starts on an even word index.
inline void emitIndirectJump(std::vector<std::uint32_t>& out, std::uint64_t target) {
    if ((out.size() % 2) != 0) out.push_back(kNop);
    out.push_back(kLdrX17Literal);
    out.push_back(kBrX17);
    out.push_back(static_cast<std::uint32_t>(target & 0xFFFFFFFFu));
    out.push_back(static_cast<std::uint32_t>(target >> 32));
}

} // namespace detail

struct RelocStep {
    bool ok{false};
    const char* reason{"instruction is not relocatable"};
};

// Relocates one instruction that will execute at `pc`, appending replacement words
// to `out`. `out` accumulates the whole prologue: internal offsets are computed
// against the trampoline start, which is what the emitted branches need.
inline RelocStep relocate(std::uint32_t insn, std::uint64_t pc,
                          std::vector<std::uint32_t>& out) {
    switch (classify(insn)) {
    case Kind::Copy:
        out.push_back(insn);
        return {true, ""};

    case Kind::Adr: {
        const bool page = ((insn >> 31) & 1u) != 0;
        const auto immlo = static_cast<std::uint64_t>((insn >> 29) & 0x3u);
        const auto immhi = static_cast<std::uint64_t>((insn >> 5) & 0x7FFFFu);
        const std::int64_t imm = signExtend((immhi << 2) | immlo, 21);
        const std::uint64_t base = page ? (pc & ~0xFFFULL) : pc;
        const auto target = static_cast<std::uint64_t>(
            static_cast<std::int64_t>(base) + (page ? (imm << 12) : imm));
        detail::emitMovAbs(out, insn & 0x1Fu, target);
        return {true, ""};
    }

    case Kind::Branch:
    case Kind::BranchLink: {
        const std::int64_t imm = signExtend(insn & 0x3FFFFFFu, 26) << 2;
        const auto target = static_cast<std::uint64_t>(static_cast<std::int64_t>(pc) + imm);
        if (classify(insn) == Kind::Branch) {
            detail::emitIndirectJump(out, target);
            return {true, ""};
        }
        // BL: x30 must hold the continuation address, which is the word after the
        // literal. adr x30, #20 => adr_pc + 20 == the word past the .quad, whatever
        // padding came before it.
        // The ldr x17 must sit on an even word index so its 8-byte literal is
        // aligned, and the adr occupies the word in front of it.
        if ((out.size() % 2) == 0) out.push_back(kNop);
        out.push_back(encodeAdr(30, 20));
        out.push_back(kLdrX17Literal);
        out.push_back(kBrX17);
        out.push_back(static_cast<std::uint32_t>(target & 0xFFFFFFFFu));
        out.push_back(static_cast<std::uint32_t>(target >> 32));
        return {true, ""};
    }

    case Kind::LiteralLoad: {
        const unsigned opc = (insn >> 30) & 0x3u;
        const unsigned rt = insn & 0x1Fu;
        if (opc == 3) { // PRFM (literal): a hint, no architectural effect
            out.push_back(kNop);
            return {true, ""};
        }
        const std::int64_t imm = signExtend((insn >> 5) & 0x7FFFFu, 19) << 2;
        // The literal has to exist in the image being hooked. Anything further than
        // +-1 MiB away is not a literal pool this engine will trust: refuse instead of
        // reading an arbitrary address.
        if (imm > (1 << 20) || imm < -(1 << 20))
            return {false, "literal pool is out of range"};
        const auto* source = reinterpret_cast<const unsigned char*>(
            static_cast<std::uintptr_t>(static_cast<std::int64_t>(pc) + imm));
        std::uint64_t value = 0;
        if (opc == 1) { // LDR Xt
            for (int i = 0; i < 8; ++i) value |= static_cast<std::uint64_t>(source[i]) << (8 * i);
        } else {
            std::uint32_t word = 0;
            for (int i = 0; i < 4; ++i)
                word |= static_cast<std::uint32_t>(source[i]) << (8 * i);
            value = (opc == 2) // LDRSW
                        ? static_cast<std::uint64_t>(
                              static_cast<std::int64_t>(static_cast<std::int32_t>(word)))
                        : static_cast<std::uint64_t>(word);
        }
        if ((out.size() % 2) != 0) out.push_back(kNop);
        // ldr Rt, #8 ; b .+16 ; .quad value
        out.push_back(encodeLdrLiteral(rt, 8, opc == 1, opc == 2));
        out.push_back(encodeB(16));
        out.push_back(static_cast<std::uint32_t>(value & 0xFFFFFFFFu));
        out.push_back(static_cast<std::uint32_t>(value >> 32));
        return {true, ""};
    }

    case Kind::CondBranch:
    case Kind::CompareBranch:
    case Kind::TestBranch: {
        std::int64_t imm = 0;
        std::uint32_t immMask = 0;
        std::uint32_t inverted = insn;
        if (classify(insn) == Kind::CondBranch) {
            imm = signExtend((insn >> 5) & 0x7FFFFu, 19) << 2;
            immMask = 0x7FFFFu << 5;
            inverted = (insn & ~0xFu) | ((insn & 0xFu) ^ 1u);
        } else if (classify(insn) == Kind::CompareBranch) {
            imm = signExtend((insn >> 5) & 0x7FFFFu, 19) << 2;
            immMask = 0x7FFFFu << 5;
            inverted = insn ^ 0x01000000u; // CBZ <-> CBNZ
        } else {
            imm = signExtend((insn >> 5) & 0x3FFFu, 14) << 2;
            immMask = 0x3FFFu << 5;
            inverted = insn ^ 0x01000000u; // TBZ <-> TBNZ
        }
        const auto target = static_cast<std::uint64_t>(static_cast<std::int64_t>(pc) + imm);

        // [inverted branch over the jump] [ldr x17 / br x17 / .quad target]
        const std::size_t branchIndex = out.size();
        out.push_back(inverted & ~immMask); // immediate patched below
        detail::emitIndirectJump(out, target);
        const auto distance =
            static_cast<std::uint32_t>((out.size() - branchIndex) * 4);
        out[branchIndex] = (inverted & ~immMask) | ((distance / 4) << 5);
        return {true, ""};
    }

    case Kind::LiteralSimd:
        return {false, "SIMD/FP literal load in prologue"};
    }
    return {false, "unclassified instruction"};
}

struct WindowResult {
    bool ok{false};
    bool selfContainedJump{false}; // window is already an unconditional absolute detour jump
    std::size_t displacedBytes{0};
    std::size_t relocatedPcRelative{0};
    const char* reason{"ok"};
};

// Extracts the target address when `insn` at `insnPc` is a PC-relative branch.
inline bool branchTarget(std::uint32_t insn, std::uint64_t insnPc,
                         std::uint64_t& targetOut) noexcept {
    std::int64_t imm = 0;
    switch (classify(insn)) {
    case Kind::Branch:
    case Kind::BranchLink:
        imm = signExtend(insn & 0x3FFFFFFu, 26) << 2;
        break;
    case Kind::CondBranch:
    case Kind::CompareBranch:
        imm = signExtend((insn >> 5) & 0x7FFFFu, 19) << 2;
        break;
    case Kind::TestBranch:
        imm = signExtend((insn >> 5) & 0x3FFFu, 14) << 2;
        break;
    default:
        return false;
    }
    targetOut = static_cast<std::uint64_t>(static_cast<std::int64_t>(insnPc) + imm);
    return true;
}

// Relocates whole instructions until at least `windowBytes` are covered.
inline WindowResult relocateWindow(const unsigned char* code, std::uint64_t pc,
                                   std::size_t windowBytes,
                                   std::vector<std::uint32_t>& out) {
    WindowResult result;
    const auto loadWord = [&](std::size_t byteOff) noexcept -> std::uint32_t {
        std::uint32_t w = 0;
        for (int i = 0; i < 4; ++i)
            w |= static_cast<std::uint32_t>(code[byteOff + i]) << (8 * i);
        return w;
    };

    // Pre-existing 16-byte absolute detour stub (`LDR Xt,#8; BR|RET Xt; .quad dest`
    // or `MOVZ; MOVK#16; MOVK#32; BR|RET`): copy verbatim as a self-contained jump
    // into the prior detour instead of decoding trailing literal address words.
    if (windowBytes == 16u) {
        const std::uint32_t w0 = loadWord(0);
        const std::uint32_t w1 = loadWord(4);
        const std::uint32_t w2 = loadWord(8);
        const std::uint32_t w3 = loadWord(12);
        const bool litJump = isLiteralAbsJump16(w0, w1, w2, w3);
        const bool movJump = !litJump && isMovkAbsJump16(w0, w1, w2, w3);
        if (litJump || movJump) {
            out.push_back(w0);
            out.push_back(w1);
            out.push_back(w2);
            out.push_back(w3);
            result.ok = true;
            result.selfContainedJump = true;
            result.displacedBytes = 16u;
            result.relocatedPcRelative = litJump ? 1u : 0u;
            return result;
        }
        // Refuse stomping a prior 4-byte near-island `B` hook whose trampoline
        // returns to `pc + 4` (signed-offset SP store right after `B`).
        if (isUnconditionalB(w0) && isSignedOffsetSpStore(w1)) {
            result.reason = "existing 4-byte branch hook requires preloader chain";
            return result;
        }
    }

    const std::uint64_t windowEnd = pc + static_cast<std::uint64_t>(windowBytes);
    std::size_t consumed = 0;
    while (consumed < windowBytes) {
        const std::uint32_t insn = loadWord(consumed);
        const std::uint64_t insnPc = pc + consumed;
        std::uint64_t target = 0;
        if (branchTarget(insn, insnPc, target) && target > pc && target < windowEnd) {
            // A branch into the middle of [pc, pc + windowBytes) would jump
            // straight into the overwritten 16-byte detour stub / address data.
            result.reason = "branch target lands inside overwritten patch window";
            return result;
        }
        const bool pcRel = isPcRelative(insn);
        const RelocStep step = relocate(insn, insnPc, out);
        if (!step.ok) {
            result.reason = step.reason;
            return result;
        }
        if (pcRel) ++result.relocatedPcRelative;
        consumed += 4;
    }
    result.ok = true;
    result.displacedBytes = consumed;
    return result;
}

} // namespace sprbedrock::arm64
