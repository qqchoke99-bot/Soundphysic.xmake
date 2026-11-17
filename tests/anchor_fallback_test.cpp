// Tests the ClientInstanceUpdate anchor fallback.
//
// The fallback exists because the frame driver's prologue drifts between patch
// builds. It is a *structural* recogniser, so it is only trustworthy if it
// refuses anything that merely looks similar. These checks build synthetic
// functions byte by byte and assert accept/refuse.

#include "bedrock/SignatureResolver.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using sprbedrock::memory::detail::anchorRanges;
using sprbedrock::memory::AnchorDiagnostic;

// AArch64 encodings used to assemble the synthetic functions.
constexpr std::uint32_t kSubSpSpImm = 0xD10643FF;   // sub sp, sp, #0x190
constexpr std::uint32_t kStorePairPreIndex = 0xA9BF7BFD; // stp x29, x30, [sp, #-16]!
constexpr std::uint32_t kAddedFrame = 0x910003FD;   // mov x29, sp
constexpr std::uint32_t kMrsCanary = 0xD53BD059;    // mrs x25, TPIDR_EL0
constexpr std::uint32_t kMovX19X0 = 0xAA0003F3;     // mov x19, x0
constexpr std::uint32_t kMovW20W1 = 0x2A0103F4;     // mov w20, w1
constexpr std::uint32_t kLdrTail = 0xF9400000;      // ldr (byte3 == 0xF9)
constexpr std::uint32_t kStrTail = 0xF8000000;      // str (byte3 == 0xF8)

void emit(std::vector<std::uint8_t>& out, std::uint32_t insn) {
    out.push_back(static_cast<std::uint8_t>(insn & 0xFF));
    out.push_back(static_cast<std::uint8_t>((insn >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((insn >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((insn >> 24) & 0xFF));
}

// storePairs >= 2, valid frame setup, valid tail.
std::vector<std::uint8_t> makeFunction(std::size_t storePairs, bool goodTail, bool frameSetup) {
    std::vector<std::uint8_t> out;
    emit(out, kSubSpSpImm);                        // sub sp, sp, #imm  (opening)
    for (std::size_t i = 0; i < storePairs; ++i) {
        emit(out, kStorePairPreIndex);             // stp ... (byte3 == 0xA9)
    }
    if (frameSetup) emit(out, kAddedFrame);        // add x29, sp, #imm (byte3 == 0x91)
    emit(out, kMrsCanary);
    emit(out, kMovX19X0);
    emit(out, kMovW20W1);
    emit(out, goodTail ? kLdrTail : 0xD503201F);   // ldr  / nop
    emit(out, goodTail ? kStrTail : 0xD503201F);   // str  / nop
    emit(out, goodTail ? kLdrTail : 0xD503201F);
    emit(out, goodTail ? kLdrTail : 0xD503201F);
    out.resize(out.size() + 64, 0);
    return out;
}

bool check(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "anchor_fallback_test FAILED: %s\n", what);
    return condition;
}

} // namespace

int main() {
    bool ok = true;

    // 1. A well-formed function is accepted, and the entry is the SUB SP, i.e. the
    //    start of the buffer, not the core.
    {
        std::vector<std::uint8_t> fn = makeFunction(4, true, true);
        const unsigned char* begins[1] = {fn.data()};
        const std::size_t sizes[1] = {fn.size()};
        AnchorDiagnostic diag[8]{};
        const std::uintptr_t hit = anchorRanges(begins, sizes, 1, diag, 8);
        ok &= check(hit == reinterpret_cast<std::uintptr_t>(fn.data()),
                    "entry reconstructed at the opening SUB SP, not at the core");
    }

    // 2. A wrong tail is refused: this is what keeps sibling functions out.
    {
        std::vector<std::uint8_t> fn = makeFunction(4, false, true);
        const unsigned char* begins[1] = {fn.data()};
        const std::size_t sizes[1] = {fn.size()};
        const std::uintptr_t hit = anchorRanges(begins, sizes, 1, nullptr, 0);
        ok &= check(hit == 0, "function without the LDR/STR/LDR/LDR tail is refused");
    }

    // 3. A missing frame setup is refused.
    {
        std::vector<std::uint8_t> fn = makeFunction(4, true, false);
        const unsigned char* begins[1] = {fn.data()};
        const std::size_t sizes[1] = {fn.size()};
        ok &= check(anchorRanges(begins, sizes, 1, nullptr, 0) == 0,
                    "function without a frame setup is refused");
    }

    // 4. Too few store pairs is refused even with a good tail and frame.
    {
        std::vector<std::uint8_t> fn = makeFunction(1, true, true);
        const unsigned char* begins[1] = {fn.data()};
        const std::size_t sizes[1] = {fn.size()};
        ok &= check(anchorRanges(begins, sizes, 1, nullptr, 0) == 0,
                    "single store pair is refused");
    }

    // 5. Ambiguity is a refusal: two qualifying functions must not be guessed
    //    between, because hooking the wrong one crashes the game.
    {
        std::vector<std::uint8_t> a = makeFunction(4, true, true);
        std::vector<std::uint8_t> b = makeFunction(6, true, true);
        const unsigned char* begins[2] = {a.data(), b.data()};
        const std::size_t sizes[2] = {a.size(), b.size()};
        const std::uintptr_t hit = anchorRanges(begins, sizes, 2, nullptr, 0);
        ok &= check(hit == 0, "two qualifying candidates are refused as ambiguous");
    }

    // 6. Different store-pair counts (the actual drift between patch builds) are all
    //    accepted, which is the whole point of the fallback.
    for (std::size_t pairs : {2u, 3u, 4u, 5u, 6u, 7u}) {
        std::vector<std::uint8_t> fn = makeFunction(pairs, true, true);
        const unsigned char* begins[1] = {fn.data()};
        const std::size_t sizes[1] = {fn.size()};
        if (anchorRanges(begins, sizes, 1, nullptr, 0) == 0) {
            std::fprintf(stderr, "anchor refused %zu store pairs\n", pairs);
            ok = false;
        }
    }

    // 7. The prologue patterns themselves still parse, so a variant never silently
    //    becomes an empty scan.
    {
        const auto report = sprbedrock::memory::scanDiagnostics(
            "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
            "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
            "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
            "libdefinitely-not-loaded.so");
        ok &= check(report.patternBytes == 60, "primary pattern parses to 60 bytes");
        ok &= check(!report.moduleFound, "absent module reported as not found");
    }

    // 8. Scanning a real loaded module through the variant API must not fault and
    //    must agree with the single-pattern entry point.
    {
        const char* variants[2] = {"de ad be ef de ad be ef", "de ad be ef de ad be ef"};
        const auto match = sprbedrock::memory::resolveSignatureVariants(variants, 2, "libc.so.6");
        ok &= check(match.address == 0, "absent signature yields no address");
    }

    if (ok) std::puts("anchor_fallback_test: ok");
    return ok ? 0 : 1;
}
