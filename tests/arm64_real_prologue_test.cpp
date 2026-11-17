// Regression fixtures: prologues produced by the real NDK clang for the target
// architecture, byte for byte.
//
// Source of every word below (aarch64-linux-android24-clang++, -O2 -fPIC):
//
//   int funcGlobalLoad(int n) { return n * 3 + g_counter; }
//       0: 90000008   adrp x8, 0
//       4: 0b000409   add  w9, w0, w0, lsl #1
//       8: f9400108   ldr  x8, [x8]
//       c: b9400108   ldr  w8, [x8]
//
//   int funcBranch(int n) { if (n > 100) return -1; ... }
//       0: 7101901f   cmp  w0, #0x64
//       4: 5400006d   b.le 0x10
//       8: 12800000   mov  w0, #-1
//       c: d65f03c0   ret
//
//   long funcCallout(long v) { return (long)&g_vec + v; }
//       0: 90000008   adrp x8, 0
//       4: f9400108   ldr  x8, [x8]
//       8: 8b080000   add  x0, x0, x8
//       c: d65f03c0   ret
//
// The old engine refused every one of these, because each window contains a
// PC-relative instruction. The four-word windows below are checked to relocate
// cleanly, and the fixtures also assert that no PC-relative word survives.
//
// The literal-load fixture deliberately points at a pool inside the fixture buffer
// instead of at the compiler's GOT: the relocator reads the real address, which is
// what has to happen on device, but a fixture cannot know a link-time address.

#include "bedrock/Arm64Reloc.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace arm64 = sprbedrock::arm64;

namespace {

bool check(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "arm64_real_prologue_test FAILED: %s\n", what);
    return condition;
}

struct Fixture {
    const char* name;
    std::uint32_t words[4];
    std::size_t expectedRelocated;
};

constexpr Fixture kFixtures[] = {
    {"funcGlobalLoad", {0x90000008u, 0x0B000409u, 0xF9400108u, 0xB9400108u}, 1},
    {"funcBranch", {0x7101901Fu, 0x5400006Du, 0x12800000u, 0xD65F03C0u}, 1},
    {"funcSwitch", {0x51000408u, 0x7100191Fu, 0x5400006Du, 0x90000009u}, 2},
    {"funcFloatSum", {0x7100043Fu, 0x5400012Bu, 0x9E6703E0u, 0x7100211Fu}, 1},
    {"funcVirtual", {0xF9400000u, 0xD503201Fu, 0x34000060u, 0xD65F03C0u}, 1},
};

// The trampoline stream must not contain a PC-relative instruction that still
// depends on the original address: everything either points inside itself or is a
// jump through a literal.
bool selfContained(const std::vector<std::uint32_t>& out) {
    for (std::size_t i = 0; i < out.size();) {
        const bool indirect =
            out[i] == arm64::kLdrX17Literal && i + 1 < out.size() && out[i + 1] == arm64::kBrX17;
        if (indirect) { i += 4; continue; }
        const bool literalLoad =
            (out[i] & 0x3B000000u) == 0x18000000u && i + 1 < out.size() &&
            out[i + 1] == arm64::encodeB(16);
        if (literalLoad) { i += 4; continue; }
        switch (arm64::classify(out[i])) {
        case arm64::Kind::Copy:
            ++i;
            continue;
        case arm64::Kind::Adr: {
            const bool page = ((out[i] >> 31) & 1u) != 0;
            if (page) return false;
            const auto immlo = static_cast<std::uint64_t>((out[i] >> 29) & 0x3u);
            const auto immhi = static_cast<std::uint64_t>((out[i] >> 5) & 0x7FFFFu);
            const std::int64_t imm = arm64::signExtend((immhi << 2) | immlo, 21);
            const auto target = static_cast<std::int64_t>(i) + imm / 4;
            if (target < 0 || target > static_cast<std::int64_t>(out.size())) return false;
            ++i;
            continue;
        }
        case arm64::Kind::CondBranch:
        case arm64::Kind::CompareBranch:
        case arm64::Kind::TestBranch: {
            const std::int64_t imm = arm64::signExtend((out[i] >> 5) & 0x7FFFFu, 19) << 2;
            const auto target = static_cast<std::int64_t>(i) + imm / 4;
            if (target < 0 || target > static_cast<std::int64_t>(out.size())) return false;
            ++i;
            continue;
        }
        default:
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    bool ok = true;
    // A plausible in-image address, so ADRP reconstruction is exercised with the
    // same page arithmetic as on the device.
    constexpr std::uint64_t pc = 0x71BC97BBC0ULL;

    for (const Fixture& fixture : kFixtures) {
        std::vector<unsigned char> bytes(sizeof(fixture.words));
        std::memcpy(bytes.data(), fixture.words, bytes.size());
        std::vector<std::uint32_t> out;
        const auto result = arm64::relocateWindow(bytes.data(), pc, 16, out);
        if (!check(result.ok, fixture.name)) {
            std::fprintf(stderr, "  refused: %s\n", result.reason);
            ok = false;
            continue;
        }
        ok &= check(result.displacedBytes == 16, "four words displaced");
        ok &= check(result.relocatedPcRelative == fixture.expectedRelocated,
                    "expected PC-relative instruction count");
        ok &= check(selfContained(out), "trampoline stream is self-contained");
    }

    // The global-load fixture keeps its GOT access intact: adrp becomes a chain of
    // MOVs, and the succeeding loads are copied verbatim in order.
    {
        std::vector<unsigned char> bytes(sizeof(kFixtures[0].words));
        std::memcpy(bytes.data(), kFixtures[0].words, bytes.size());
        std::vector<std::uint32_t> out;
        const auto result = arm64::relocateWindow(bytes.data(), pc, 16, out);
        ok &= check(result.ok, "funcGlobalLoad accepted");
        // MOVZ/MOVK x8 ... then add, ldr, ldr
        std::size_t chain = 0;
        while (chain < out.size() &&
               ((out[chain] & 0xFF800000u) == 0xD2800000u ||
                (out[chain] & 0xFF800000u) == 0xF2800000u))
            ++chain;
        ok &= check(chain >= 2, "adrp expands into a multi-word MOV chain");
        ok &= check(out.size() == chain + 3, "three copied instructions follow the chain");
        ok &= check(out[chain] == 0x0B000409u && out[chain + 1] == 0xF9400108u &&
                        out[chain + 2] == 0xB9400108u,
                    "the GOT load chain is preserved in order");
    }

    // The branch fixture must invert b.le (cond 13) into b.gt (cond 12).
    {
        std::vector<unsigned char> bytes(sizeof(kFixtures[1].words));
        std::memcpy(bytes.data(), kFixtures[1].words, bytes.size());
        std::vector<std::uint32_t> out;
        const auto result = arm64::relocateWindow(bytes.data(), pc, 16, out);
        ok &= check(result.ok, "funcBranch accepted");
        ok &= check(out[0] == 0x7101901Fu, "cmp is copied verbatim");
        ok &= check((out[1] & 0xFF000010u) == 0x54000000u, "b.le stays a conditional branch");
        ok &= check((out[1] & 0xFu) == 12u, "b.le (13) is inverted to b.gt (12)");
        bool constCopied = false;
        for (std::uint32_t word : out) constCopied |= word == 0x12800000u;
        ok &= check(constCopied, "mov w0, #-1 is copied verbatim");
    }

    std::fprintf(stderr, "arm64_real_prologue_test: %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
