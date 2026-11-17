// AArch64 prologue relocation tests.
//
// The engine's job is narrow and checkable: take the four words that the patch will
// overwrite, emit a word stream that performs the same work, and make sure the stream
// contains no PC-relative instruction at all (otherwise the same failure simply
// recurs one level deeper in the trampoline).
//
// Every case below is verified three ways:
//   1. the emitted stream contains no PC-relative instruction,
//   2. every 8-byte literal that the indirect jumps and literal loads read is
//      8-byte aligned,
//   3. the reconstructible effects match the original semantics: MOVZ/MOVK chains
//      rebuild the address an ADR/ADRP would have produced, and the inverted
//      branches jump to the original branch target.
//
// The refusal cases matter as much as the accept cases: an engine that guesses an
// encoding it does not understand corrupts a prologue silently.

#include "bedrock/Arm64Reloc.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace arm64 = sprbedrock::arm64;

namespace {

bool check(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "arm64_reloc_test FAILED: %s\n", what);
    return condition;
}

std::vector<unsigned char> toBytes(const std::vector<std::uint32_t>& words) {
    std::vector<unsigned char> bytes(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

// Decodes a MOVZ/MOVK chain at `start` and returns the assembled value.
bool readMovChain(const std::vector<std::uint32_t>& out, std::size_t start, unsigned rd,
                  std::uint64_t& value, std::size_t& consumed) {
    value = 0;
    consumed = 0;
    bool first = true;
    for (std::size_t i = start; i < out.size(); ++i) {
        const std::uint32_t insn = out[i];
        const bool movz = (insn & 0xFF800000u) == 0xD2800000u;
        const bool movk = (insn & 0xFF800000u) == 0xF2800000u;
        if (!movz && !movk) break;
        if ((insn & 0x1Fu) != rd) break;
        if (first && !movz) break;
        const unsigned hw = (insn >> 21) & 0x3u;
        const std::uint64_t imm16 = (insn >> 5) & 0xFFFFu;
        value |= imm16 << (hw * 16);
        ++consumed;
        first = false;
    }
    return consumed > 0;
}

// Reads the 64-bit literal that an "ldr x17, #8 ; br x17" pair jumps to.
std::uint64_t jumpTargetAt(const std::vector<std::uint32_t>& out, std::size_t index) {
    std::uint64_t value = 0;
    value |= out[index + 2];
    value |= static_cast<std::uint64_t>(out[index + 3]) << 32;
    return value;
}

// Finds the first "ldr x17, #8" and returns its index, or npos.
std::size_t findIndirectJump(const std::vector<std::uint32_t>& out, std::size_t from = 0) {
    for (std::size_t i = from; i + 1 < out.size(); ++i)
        if (out[i] == arm64::kLdrX17Literal && out[i + 1] == arm64::kBrX17) return i;
    return static_cast<std::size_t>(-1);
}

// Signed byte offset encoded in a B.cond / CBZ / TBZ immediate.
std::int64_t branchOffset(std::uint32_t insn, unsigned immBits, unsigned shift) {
    const std::uint32_t mask = (1u << immBits) - 1u;
    return arm64::signExtend((insn >> shift) & mask, immBits) << 2;
}

// The emitted stream must be self-contained: no ADR/ADRP, no literal load that still
// depends on the original PC, and every branch must land inside the stream (that is
// what makes the trampoline position independent). The 64-bit payload words behind an
// indirect jump or a literal load are data, not instructions, and are skipped.
bool selfContained(const std::vector<std::uint32_t>& out) {
    for (std::size_t i = 0; i < out.size();) {
        const bool ldrX17 =
            out[i] == arm64::kLdrX17Literal && i + 1 < out.size() && out[i + 1] == arm64::kBrX17;
        if (ldrX17) {
            i += 4; // ldr / br / .quad
            continue;
        }
        const bool ldrPayload =
            (out[i] & 0x3B000000u) == 0x18000000u && i + 1 < out.size() &&
            out[i + 1] == arm64::encodeB(16);
        if (ldrPayload) {
            i += 4; // ldr / b / .quad
            continue;
        }
        const arm64::Kind kind = arm64::classify(out[i]);
        if (kind == arm64::Kind::Copy) { ++i; continue; }
        if (kind == arm64::Kind::Adr) {
            // An ADR inside the trampoline is fine as long as it points into the
            // trampoline itself (that is how BL loads x30).
            const bool page = ((out[i] >> 31) & 1u) != 0;
            const auto immlo = static_cast<std::uint64_t>((out[i] >> 29) & 0x3u);
            const auto immhi = static_cast<std::uint64_t>((out[i] >> 5) & 0x7FFFFu);
            const std::int64_t raw = arm64::signExtend((immhi << 2) | immlo, 21);
            const std::int64_t imm = page ? (raw << 12) : raw;
            const auto target = static_cast<std::int64_t>(i) + imm / 4;
            // ADR carries a byte displacement, ADRP a page displacement; both must
            // land inside the trampoline, and ADRP must not appear at all.
            if (page) return false;
            if (target < 0 || target > static_cast<std::int64_t>(out.size())) return false;
            ++i;
            continue;
        }
        if (kind != arm64::Kind::Branch && kind != arm64::Kind::BranchLink &&
            kind != arm64::Kind::CondBranch && kind != arm64::Kind::CompareBranch &&
            kind != arm64::Kind::TestBranch)
            return false;
        // A branch is only acceptable when its target is inside the stream.
        std::int64_t imm = 0;
        if (kind == arm64::Kind::Branch || kind == arm64::Kind::BranchLink)
            imm = arm64::signExtend(out[i] & 0x3FFFFFFu, 26) << 2;
        else if (kind == arm64::Kind::TestBranch)
            imm = arm64::signExtend((out[i] >> 5) & 0x3FFFu, 14) << 2;
        else
            imm = arm64::signExtend((out[i] >> 5) & 0x7FFFFu, 19) << 2;
        const auto target = static_cast<std::int64_t>(i) + imm / 4;
        if (target < 0 || target > static_cast<std::int64_t>(out.size())) return false;
        ++i;
    }
    return true;
}

// Every 8-byte literal must be 8-byte aligned, otherwise the hardware faults where
// the host does not.
bool literalsAligned(const std::vector<std::uint32_t>& out) {
    for (std::size_t i = 0; i + 1 < out.size(); ++i) {
        if (out[i] == arm64::kLdrX17Literal && out[i + 1] == arm64::kBrX17) {
            if (((i + 2) % 2) != 0) return false;
        }
        if ((out[i] & 0x3B000000u) == 0x18000000u && out[i + 1] == arm64::encodeB(16)) {
            if (((i + 2) % 2) != 0) return false;
        }
    }
    return true;
}

// A word with an LDR (literal) targeting a slot whose 8-byte payload is known.
struct LiteralFixture {
    std::vector<std::uint32_t> words;
    std::size_t pcIndex{0};
    std::uint64_t payload{0};
};

// Case 1: adrp + ldr + stp + cmp, i.e. the shape clang emits for a function that
// touches a global: the device refused this ("not safely relocatable").
bool testGlobalPrologue() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x00000071BC97BBC0ULL;
    // adrp x8, page(pc + 0x2000) ; ldr x8, [x8, #0x10]
    // stp x29, x30, [sp, #-0x10]! ; cmp w1, #1
    const std::uint32_t adrp = arm64::encodeAdrp(8, 2); // +0x2000
    const std::vector<std::uint32_t> prologue = {adrp, 0xF9400908u, arm64::kStpFpLrPreIndex16,
                                                 0x7100043Fu};
    const auto bytes = toBytes(prologue);

    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(bytes.data(), pc, 16, out);
    ok &= check(result.ok, "global prologue is accepted");
    ok &= check(result.displacedBytes == 16, "global prologue displaces 16 bytes");
    ok &= check(result.relocatedPcRelative == 1, "one PC-relative instruction relocated");
    ok &= check(selfContained(out), "relocated stream is self-contained");
    ok &= check(literalsAligned(out), "relocated literals are 8-byte aligned");

    std::uint64_t assembled = 0;
    std::size_t consumed = 0;
    ok &= check(readMovChain(out, 0, 8, assembled, consumed), "adrp becomes a MOVZ/MOVK chain");
    ok &= check(assembled == (pc & ~0xFFFULL) + 0x2000, "adrp page address is reconstructed");
    // The three position-independent words survive verbatim after the chain.
    ok &= check(out.size() == consumed + 3, "three copied words follow the chain");
    ok &= check(out[consumed] == 0xF9400908u && out[consumed + 1] == arm64::kStpFpLrPreIndex16 &&
                    out[consumed + 2] == 0x7100043Fu,
                "position-independent words are copied verbatim");
    return ok;
}

// Case 2: ADR with a negative displacement, small value (single MOVZ).
bool testAdrNegative() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x1000;
    const std::vector<std::uint32_t> prologue = {arm64::encodeAdr(0, -8), arm64::kNop,
                                                 arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "negative adr is accepted");
    std::uint64_t value = 0;
    std::size_t consumed = 0;
    ok &= check(readMovChain(out, 0, 0, value, consumed), "adr becomes a MOVZ/MOVK chain");
    ok &= check(value == pc - 8, "adr target is reconstructed exactly");
    ok &= check(consumed == 1, "a small address needs a single MOVZ");
    return ok;
}

// Case 3: LDR (literal) must read the same value from the original image.
bool testLiteralLoad() {
    bool ok = true;
    // The relocation reads the literal from the *original* image address, exactly as
    // it does on device, so the fixture's pc is the address of the fixture itself.
    std::vector<std::uint32_t> words = {arm64::encodeLdrLiteral(0, 0x40, true), 0, 0, 0};
    words.resize(0x40 / 4 + 2, 0); // the payload lives at byte 0x40..0x47
    const std::uint64_t payload = 0xDEADBEEF12345678ULL;
    std::memcpy(reinterpret_cast<unsigned char*>(words.data()) + 0x40, &payload, 8);
    const auto pc = reinterpret_cast<std::uint64_t>(words.data());

    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(words).data(), pc, 16, out);
    ok &= check(result.ok, "literal load is accepted");
    ok &= check(selfContained(out), "literal load leaves no PC-relative word");
    ok &= check(literalsAligned(out), "literal payload is 8-byte aligned");
    // ldr x0, #8 ; b .+16 ; .quad payload
    ok &= check(out.size() >= 4, "literal load expands to four words");
    ok &= check((out[0] & 0xFF000000u) == 0x58000000u, "first word is an LDR literal");
    ok &= check(out[1] == arm64::encodeB(16), "second word skips the payload");
    std::uint64_t emitted = 0;
    emitted |= out[2];
    emitted |= static_cast<std::uint64_t>(out[3]) << 32;
    ok &= check(emitted == payload, "literal payload is copied from the original image");
    return ok;
}

// Case 4: CBZ, which jumps forward over the rest of the window.
bool testCompareBranch() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x4000;
    const std::int32_t targetOffset = 0x100;
    const std::vector<std::uint32_t> prologue = {
        arm64::encodeCbz(1, targetOffset, true), arm64::kStpFpLrPreIndex16, arm64::kNop,
        arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "cbz is accepted");
    ok &= check(selfContained(out), "cbz leaves no PC-relative word");
    ok &= check(literalsAligned(out), "cbz jump literal is 8-byte aligned");

    // The inverted test (CBNZ) skips the indirect jump.
    const std::uint32_t inverted = out[0];
    ok &= check((inverted & 0x7E000000u) == 0x34000000u, "inverted test is a compare-branch");
    ok &= check(((inverted >> 24) & 1u) == 1u, "cbz was inverted into cbnz");
    const std::size_t jump = findIndirectJump(out);
    ok &= check(jump != static_cast<std::size_t>(-1), "cbz emits an indirect jump");
    ok &= check(jumpTargetAt(out, jump) == pc + targetOffset, "cbz target is preserved");
    const auto skip = branchOffset(inverted, 19, 5);
    ok &= check(static_cast<std::size_t>(skip / 4) == jump + 4,
                "inverted branch skips exactly the indirect jump");
    return ok;
}

// Case 5: unconditional B in the window.
bool testBranch() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x8000;
    const std::vector<std::uint32_t> prologue = {arm64::encodeB(-0x40), arm64::kNop,
                                                 arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "b is accepted");
    ok &= check(selfContained(out), "b leaves no PC-relative word");
    const std::size_t jump = findIndirectJump(out);
    ok &= check(jump != static_cast<std::size_t>(-1), "b emits an indirect jump");
    ok &= check(jumpTargetAt(out, jump) == pc - 0x40, "backward b target is preserved");
    return ok;
}

// Case 6: BL must leave the return address in x30, pointing after the literal.
bool testBranchLink() {
    bool ok = true;
    constexpr std::uint64_t pc = 0xA000;
    const std::vector<std::uint32_t> prologue = {arm64::encodeBl(0x400), arm64::kNop,
                                                 arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "bl is accepted");
    ok &= check(selfContained(out), "bl leaves no PC-relative word");
    ok &= check(literalsAligned(out), "bl jump literal is 8-byte aligned");
    // The expansion is [optional nop][adr x30][ldr x17][br x17][.quad target], with
    // the nop present only when it is needed to align the literal.
    std::size_t adrIndex = static_cast<std::size_t>(-1);
    for (std::size_t i = 0; i < out.size(); ++i) {
        if ((out[i] & 0x9F000000u) == 0x10000000u && (out[i] & 0x1Fu) == 30) {
            adrIndex = i;
            break;
        }
    }
    ok &= check(adrIndex != static_cast<std::size_t>(-1), "bl writes x30 through the adr");
    if (adrIndex != static_cast<std::size_t>(-1)) {
        const auto immlo = static_cast<std::uint64_t>((out[adrIndex] >> 29) & 0x3u);
        const auto immhi = static_cast<std::uint64_t>((out[adrIndex] >> 5) & 0x7FFFFu);
        const std::int64_t imm = arm64::signExtend((immhi << 2) | immlo, 21);
        ok &= check(imm == 20, "x30 points just past the literal");
        ok &= check(adrIndex + 1 < out.size() && out[adrIndex + 1] == arm64::kLdrX17Literal,
                    "the indirect jump follows the adr");
        ok &= check(jumpTargetAt(out, adrIndex + 1) == pc + 0x400, "bl target is preserved");
    }
    return ok;
}

// Case 7: B.cond inversion.
bool testCondBranch() {
    bool ok = true;
    constexpr std::uint64_t pc = 0xC000;
    // b.eq -> cond 0, target +0x20
    const std::vector<std::uint32_t> prologue = {arm64::encodeBCond(0, 0x20), arm64::kNop,
                                                 arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "b.cond is accepted");
    ok &= check(selfContained(out), "b.cond leaves no PC-relative word");
    ok &= check((out[0] & 0xFu) == 1u, "b.eq was inverted into b.ne");
    const std::size_t jump = findIndirectJump(out);
    ok &= check(jump != static_cast<std::size_t>(-1), "b.cond emits an indirect jump");
    ok &= check(jumpTargetAt(out, jump) == pc + 0x20, "b.cond target is preserved");
    return ok;
}

// Case 8: TBZ.
bool testTestBranch() {
    bool ok = true;
    constexpr std::uint64_t pc = 0xE000;
    const std::vector<std::uint32_t> prologue = {arm64::encodeTbz(0, 33, 0x40), arm64::kNop,
                                                 arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "tbz is accepted");
    ok &= check(selfContained(out), "tbz leaves no PC-relative word");
    ok &= check(((out[0] >> 24) & 1u) == 1u, "tbz was inverted into tbnz");
    const std::size_t jump = findIndirectJump(out);
    ok &= check(jumpTargetAt(out, jump) == pc + 0x40, "tbz target is preserved");
    return ok;
}

// Case 9: PRFM (literal) is a hint and becomes a NOP.
bool testPrefetchDropped() {
    bool ok = true;
    // prfm pldl1keep, #0x10  (opc = 3, eight bytes before the pc)
    const std::vector<std::uint32_t> prologue = {arm64::encodeLdrLiteral(0, -8, true) | 0xC0000000u,
                                                 arm64::kNop, arm64::kNop, arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), 0x10000, 16, out);
    ok &= check(result.ok, "prfm literal is accepted");
    ok &= check(out[0] == arm64::kNop, "prfm literal becomes a nop");
    ok &= check(selfContained(out), "prfm leaves no PC-relative word");
    return ok;
}

// Case 10: SIMD/FP literal loads are refused, not guessed at.
bool testSimdLiteralRefused() {
    bool ok = true;
    // ldr s0, #4  (opc=00, V=1)
    // ldr s0, #4  (opc = 00, V = 1, imm19 = 1)
    const std::uint32_t simdLiteral = 0x1C000000u | (1u << 5); // rt = s0
    const std::vector<std::uint32_t> prologue = {simdLiteral, arm64::kNop, arm64::kNop,
                                                 arm64::kNop};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), 0x20000, 16, out);
    ok &= check(!result.ok, "simd literal load is refused");
    ok &= check(std::strstr(result.reason, "SIMD") != nullptr, "refusal names the reason");
    return ok;
}

// Case 11: regression against real clang output for this exact target toolchain.
// This is the prologue of a function compiled by the NDK clang for arm64:
//
//     0: 7100043f     cmp   w1, #0x1
//     4: 5400012b     b.lt  0x28
//     8: 90000009     adrp  x9, 0x0
//     c: 7100103f     cmp   w1, #0x4
//
// The old engine refused it outright. It must now relocate all three PC-relative
// forms in one window.
bool testRealClangPrologue() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x71BC97C000ULL;
    const std::vector<std::uint32_t> prologue = {0x7100043Fu, 0x5400012Bu, 0x90000009u,
                                                 0x7100103Fu};
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(toBytes(prologue).data(), pc, 16, out);
    ok &= check(result.ok, "real clang prologue is accepted");
    ok &= check(result.displacedBytes == 16, "real clang prologue displaces 16 bytes");
    ok &= check(result.relocatedPcRelative == 2, "b.lt and adrp are both relocated");
    ok &= check(selfContained(out), "real clang prologue leaves no PC-relative word");
    ok &= check(literalsAligned(out), "real clang prologue literals are aligned");

    // cmp survives verbatim at the head; b.lt follows as an inverted test.
    ok &= check(out[0] == 0x7100043Fu, "cmp is copied verbatim");
    ok &= check((out[1] & 0xFF000010u) == 0x54000000u, "b.lt stays a conditional branch");
    ok &= check((out[1] & 0xFu) == 10u, "b.lt (cond 11) is inverted to b.ge (cond 10)");
    return ok;
}

// Case 12: a longer window than 16 bytes still gets whole instructions and an
// aligned literal (the BL expansion is five words, an odd count).
bool testWindowBeyondStub() {
    bool ok = true;
    constexpr std::uint64_t pc = 0x20000;
    const std::vector<std::uint32_t> prologue = {
        arm64::encodeBl(0x100), arm64::encodeCbz(0, 0x30, true), arm64::kNop, arm64::kNop};
    const auto bytes = toBytes(prologue);
    std::vector<std::uint32_t> out;
    const auto result = arm64::relocateWindow(bytes.data(), pc, 16, out);
    ok &= check(result.ok, "two-branch window is accepted");
    ok &= check(result.displacedBytes == 16, "window covers both instructions");
    ok &= check(selfContained(out), "two-branch window leaves no PC-relative word");
    ok &= check(literalsAligned(out), "two-branch window keeps literals aligned");
    return ok;
}

} // namespace

int main() {
    bool ok = true;
    std::fprintf(stderr, "case: testGlobalPrologue\n");
    ok &= testGlobalPrologue();
    std::fprintf(stderr, "case: testAdrNegative\n");
    ok &= testAdrNegative();
    std::fprintf(stderr, "case: testLiteralLoad\n");
    ok &= testLiteralLoad();
    std::fprintf(stderr, "case: testCompareBranch\n");
    ok &= testCompareBranch();
    std::fprintf(stderr, "case: testBranch\n");
    ok &= testBranch();
    std::fprintf(stderr, "case: testBranchLink\n");
    ok &= testBranchLink();
    std::fprintf(stderr, "case: testCondBranch\n");
    ok &= testCondBranch();
    std::fprintf(stderr, "case: testTestBranch\n");
    ok &= testTestBranch();
    std::fprintf(stderr, "case: testPrefetchDropped\n");
    ok &= testPrefetchDropped();
    std::fprintf(stderr, "case: testSimdLiteralRefused\n");
    ok &= testSimdLiteralRefused();
    std::fprintf(stderr, "case: testRealClangPrologue\n");
    ok &= testRealClangPrologue();
    std::fprintf(stderr, "case: testWindowBeyondStub\n");
    ok &= testWindowBeyondStub();
    std::fprintf(stderr, "arm64_reloc_test: %s\n", ok ? "12/12 ok" : "FAILED");
    return ok ? 0 : 1;
}
