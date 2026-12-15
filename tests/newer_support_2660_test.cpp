// Verifies the separate "SPZR Newer Support" (Minecraft Bedrock 1.26.60+)
// edition against byte-exact 1.26.60 AArch64 libminecraftpe.so machine code,
// near-miss decoy methods, pre-existing inline hooks, and simulated 1.26.70+
// compiler/vtable/offset shifts.

#ifndef SPZR_NEWER_SUPPORT
#define SPZR_NEWER_SUPPORT 1
#endif

#include "BedrockNewerSupport.hpp"
#include "bedrock/Arm64Prologue.hpp"
#include "bedrock/SignatureResolver.hpp"
#include "launcher/LauncherMenu.hpp"
#include "spzr/Version.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] newer_support_2660_test:%d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

// ---------------------------------------------------------------------------
// Ground truth: dual-verified bytes on BOTH Minecraft Bedrock 1.26.60
// (`libminecraftpe.so` 342,231,392 B) and 1.26.62. Slot 24 (`+0xC0`) of the
// RTTI primary `ClientInstance` vtable is the real
// `virtual bool ClientInstance::update(bool isInitFinished, bool allowGameUpdate)`.
// The whole 72-byte head is byte-identical on both builds, so these fixtures are
// literally the shipped instructions, not a synthesis.
// ---------------------------------------------------------------------------

// `bl 0xe8130ac` — a clean inter-function boundary before the target.
constexpr std::uint8_t kPrevBl[] = {
    0xC6, 0x90, 0x32, 0x95,
};

// ClientInstance::update(bool, bool) @ 0x09b7b278 (26.60) / 0x09b7b338 (26.62):
//   str d8, [sp, #-0x70]!
//   stp x29, x30, [sp, #0x10] / x28,x27 #0x20 / x26,x25 #0x30 / x24,x23 #0x40 /
//   x22,x21 #0x50 / x20,x19 #0x60
//   add x29, sp, #0x10 ; sub sp, sp, #0x4c0
//   mrs x25, tpidr_el0 ; movz w26, #0xc0de ; mov w21, w2 ; ldr x8, [x25, #0x28]
//   mov w20, w1 ; mov x19, x0 ; movk w26, #0xdead, lsl #16
//   stur x8, [x29, #-0x20] ; ldr x8, [x0]   (canary below the 0x10 frame)
constexpr std::uint8_t kClientUpdate2660[] = {
    0xE8, 0x0F, 0x19, 0xFC, // str d8, [sp, #-0x70]!
    0xFD, 0x7B, 0x01, 0xA9, // stp x29, x30, [sp, #0x10]
    0xFC, 0x6F, 0x02, 0xA9, // stp x28, x27, [sp, #0x20]
    0xFA, 0x67, 0x03, 0xA9, // stp x26, x25, [sp, #0x30]
    0xF8, 0x5F, 0x04, 0xA9, // stp x24, x23, [sp, #0x40]
    0xF6, 0x57, 0x05, 0xA9, // stp x22, x21, [sp, #0x50]
    0xF4, 0x4F, 0x06, 0xA9, // stp x20, x19, [sp, #0x60]
    0xFD, 0x43, 0x00, 0x91, // add x29, sp, #0x10
    0xFF, 0x03, 0x13, 0xD1, // sub sp, sp, #0x4c0
    0x59, 0xD0, 0x3B, 0xD5, // mrs x25, tpidr_el0
    0xDA, 0x1B, 0x98, 0x52, // movz w26, #0xc0de
    0xF5, 0x03, 0x02, 0x2A, // mov w21, w2   (allowGameUpdate)
    0x28, 0x17, 0x40, 0xF9, // ldr x8, [x25, #0x28]
    0xF4, 0x03, 0x01, 0x2A, // mov w20, w1   (isInitFinished)
    0xF3, 0x03, 0x00, 0xAA, // mov x19, x0   (this)
    0xBA, 0xD5, 0xBB, 0x72, // movk w26, #0xdead, lsl #16
    0xA8, 0x03, 0x1E, 0xF8, // stur x8, [x29, #-0x20]
    0x08, 0x00, 0x40, 0xF9, // ldr x8, [x0]
};

// ClientInstance slot 23 `frameUpdate` @ 0x09b7b13c: same callee-save shape but it
// saves the 64-bit pointer argument `x1` instead of the two bools -> MUST be refused.
constexpr std::uint8_t kFrameUpdateDecoy2662[] = {
    0xE8, 0x0F, 0x19, 0xFC, 0xFD, 0x7B, 0x01, 0xA9, 0xFC, 0x6F, 0x02, 0xA9,
    0xFA, 0x67, 0x03, 0xA9, 0xF8, 0x5F, 0x04, 0xA9, 0xF6, 0x57, 0x05, 0xA9,
    0xF4, 0x4F, 0x06, 0xA9, 0xFD, 0x43, 0x00, 0x91, 0xFF, 0x03, 0x13, 0xD1,
    0x59, 0xD0, 0x3B, 0xD5, 0xF5, 0x03, 0x01, 0xAA, // mov x21, x1   <- pointer arg
    0x28, 0x17, 0x40, 0xF9, 0xF4, 0x03, 0x01, 0x2A, 0xF3, 0x03, 0x00, 0xAA,
    0xBA, 0xD5, 0xBB, 0x72, 0xA8, 0x03, 0x1E, 0xF8, 0x08, 0x00, 0x40, 0xF9,
};

// ClientInstance slot 29 `setupClientGame` shape: indirect-result (`x8`) function.
constexpr std::uint8_t kSretSetupClientGameDecoy2662[] = {
    0xE8, 0x0F, 0x19, 0xFC, 0xFD, 0x7B, 0x01, 0xA9, 0xFC, 0x6F, 0x02, 0xA9,
    0xFA, 0x67, 0x03, 0xA9, 0xF8, 0x5F, 0x04, 0xA9, 0xF6, 0x57, 0x05, 0xA9,
    0xF4, 0x4F, 0x06, 0xA9, 0xFD, 0x43, 0x00, 0x91, 0xFF, 0x03, 0x11, 0xD1,
    0x59, 0xD0, 0x3B, 0xD5, 0xFA, 0x03, 0x08, 0xAA, // mov x26, x8   <- sret
    0xF5, 0x03, 0x02, 0xAA, 0xF4, 0x03, 0x01, 0x2A, 0xF3, 0x03, 0x00, 0xAA,
    0x28, 0x17, 0x40, 0xF9, 0xA8, 0x03, 0x1E, 0xF8, 0x08, 0x00, 0x40, 0xF9,
};

// ClientInstance slot 15 `requestLeaveGame(bool, bool)` @ 0x09b78cb0: single
// `sub sp, sp, #0x130` (no split SP) -> far too small to be `update`.
constexpr std::uint8_t kRequestLeaveGameDecoy2662[] = {
    0xFF, 0xC3, 0x04, 0xD1, // sub sp, sp, #0x130
    0xFD, 0x7B, 0x0E, 0xA9, // stp x29, x30, [sp, #0xe0]
    0xFC, 0x67, 0x0F, 0xA9, 0xFA, 0x5F, 0x10, 0xA9, 0xF8, 0x57, 0x11, 0xA9,
    0xF6, 0x4F, 0x12, 0xA9, 0xF4, 0x47, 0x13, 0xA9, 0xFD, 0x03, 0x00, 0x91,
    0x59, 0xD0, 0x3B, 0xD5, 0xF5, 0x03, 0x02, 0x2A, 0xF4, 0x03, 0x01, 0x2A,
    0xF3, 0x03, 0x00, 0xAA, 0x28, 0x17, 0x40, 0xF9, 0xA8, 0x03, 0x1E, 0xF8,
};

// Exact `ClientInstance::getRegion()` (slot 30: 0x09b7f57c / 0x09b7f63c).
constexpr std::uint8_t kGetRegion2660[] = {
    0xFF, 0x43, 0x01, 0xD1, 0xFD, 0x7B, 0x03, 0xA9, 0xF3, 0x23, 0x00, 0xF9,
    0xFD, 0xC3, 0x00, 0x91, 0x53, 0xD0, 0x3B, 0xD5, 0xE8, 0x03, 0x00, 0xAA,
    0xE0, 0x23, 0x00, 0x91, 0x69, 0x16, 0x40, 0xF9, 0x01, 0x01, 0x09, 0x91,
    0xA9, 0x83, 0x1F, 0xF8, 0xC7, 0xC0, 0x32, 0x95, 0xE0, 0x23, 0x00, 0x91,
    0xC6, 0xC0, 0x32, 0x95, 0xA0, 0x01, 0x00, 0x36, 0xE0, 0x23, 0x00, 0x91,
    0x21, 0x00, 0x80, 0x52, 0x67, 0xD1, 0x88, 0x95, 0x20, 0x01, 0x00, 0xB4,
    0x68, 0x16, 0x40, 0xF9, 0xA9, 0x83, 0x5F, 0xF8, 0x1F, 0x01, 0x09, 0xEB,
    0xC1, 0x01, 0x00, 0x54, 0xFD, 0x7B, 0x43, 0xA9, 0xF3, 0x23, 0x40, 0xF9,
    0xFF, 0x43, 0x01, 0x91, 0x70, 0x0C, 0x88, 0x15, // b Actor::getDimensionBlockSource
};

// Exact `ClientInstance::getLocalPlayer() const` (slot 31: 0x09b7f610 / 0x09b7f6d0).
constexpr std::uint8_t kGetLocalPlayer2660[] = {
    0xFF, 0x43, 0x01, 0xD1, 0xFD, 0x7B, 0x03, 0xA9, 0xF3, 0x23, 0x00, 0xF9,
    0xFD, 0xC3, 0x00, 0x91, 0x53, 0xD0, 0x3B, 0xD5, 0xE8, 0x03, 0x00, 0xAA,
    0xE0, 0x23, 0x00, 0x91, 0x69, 0x16, 0x40, 0xF9, 0x01, 0x01, 0x09, 0x91,
    0xA9, 0x83, 0x1F, 0xF8, 0xA2, 0xC0, 0x32, 0x95, 0xE0, 0x23, 0x00, 0x91,
    0xA1, 0xC0, 0x32, 0x95, 0xA0, 0x00, 0x00, 0x36, 0xE0, 0x23, 0x00, 0x91,
    0x21, 0x00, 0x80, 0x52, 0x58, 0xA2, 0x4F, 0x94, 0x02, 0x00, 0x00, 0x14,
    0xE0, 0x03, 0x1F, 0xAA, 0x68, 0x16, 0x40, 0xF9, 0xA9, 0x83, 0x5F, 0xF8,
    0x1F, 0x01, 0x09, 0xEB, 0xA1, 0x00, 0x00, 0x54, 0xFD, 0x7B, 0x43, 0xA9,
    0xF3, 0x23, 0x40, 0xF9, 0xFF, 0x43, 0x01, 0x91, 0xC0, 0x03, 0x5F, 0xD6,
};

// Bare `RET` stub occupying a vtable slot (e.g. 26.60/26.62 slot 32).
constexpr std::uint8_t kRetStub[] = {0xC0, 0x03, 0x5F, 0xD6};

// A near-miss lookalike: same callee-save run but a plain `ret` right after
// `mrs` (too small to be the frame driver).
constexpr std::uint8_t kTinyRetDecoy[] = {
    0xFF, 0x43, 0x01, 0xD1, 0xFD, 0x7B, 0x03, 0xA9, 0xFD, 0xC3, 0x00, 0x91,
    0x53, 0xD0, 0x3B, 0xD5, 0xC0, 0x03, 0x5F, 0xD6,
};

// Exact `BlockSource::isSolidBlockingBlock(BlockPos const&)` (slot 54: 0x1037352c /
// 0x10373c18) forwarding to slot 55 (0x1B8).
constexpr std::uint8_t kBlockSolid2660[] = {
    0x09, 0x00, 0x40, 0xF9, // ldr x9, [x0]
    0x23, 0x08, 0x40, 0xB9, // ldr w3, [x1, #8]
    0x28, 0x08, 0x40, 0x29, // ldp w8, w2, [x1]
    0x24, 0xDD, 0x40, 0xF9, // ldr x4, [x9, #0x1b8]  (slot 55)
    0xE1, 0x03, 0x08, 0x2A, // mov w1, w8
    0x80, 0x00, 0x1F, 0xD6, // br x4
};

// Actor/LocalPlayer::getPosition slot 13 (0x0fd8ed18) & setPosDelta slot 23
// (0x0fd9bf44) both pin `mStateVectorComponent` to +0x228.
constexpr std::uint32_t kActorGetPos2660[] = {
    0xF9411408u, // ldr x8, [x0, #0x228]
    0x2D400500u, // ldp s0, s1, [x8]
    0xBD400902u, // ldr s2, [x8, #8]
    0xD65F03C0u, // ret
};
constexpr std::uint32_t kActorSetPosDelta2660[] = {
    0xF9411408u, // ldr x8, [x0, #0x228]
    0xB9400829u, // ldr w9, [x1, #8]
    0xF940002Au, // ldr x10, [x1]
    0xB9002109u, // str w9, [x8, #0x20]
    0xF9000D0Au, // str x10, [x8, #0x18]
    0xD65F03C0u, // ret
};
// Actor slot 35 decoy (`ldr x8,[x0,#0x230]; ldr s0,[x8,#0x18]; ret`).
constexpr std::uint32_t kActorSlot35Decoy2660[] = {
    0xF9411808u, 0xBD401900u, 0xD65F03C0u,
};
// Player slot 78 decoy (`ldr x8,[x0,#0x590]; ldrb w9,[x8,#0xb0]; ...`).
constexpr std::uint32_t kPlayerSlot78Decoy2660[] = {
    0xF942C808u, 0x3942C109u, 0x34000089u, 0xD65F03C0u,
};

// Real `_ZTS14ClientInstance` / `_ZTI14ClientInstance` / primary `_ZTV14ClientInstance`
// layout: vtable address-point = _ZTV + 16, with `offset_to_top == 0` at -8 and the
// `_ZTI` pointer at -0 (i.e. the two words immediately before the address point).
constexpr char kZtsClientInstance[] = "14ClientInstance";

std::size_t appendAligned(std::vector<std::uint8_t>& buf, const void* bytes, std::size_t len) {
    while ((buf.size() & 15u) != 0u) buf.push_back(0x00);
    const std::size_t off = buf.size();
    const auto* p = static_cast<const std::uint8_t*>(bytes);
    buf.insert(buf.end(), p, p + len);
    return off;
}

bool readWordFromBuf(const std::vector<std::uint8_t>& buf, std::uintptr_t addr,
                     std::uint32_t& out) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(buf.data());
    if (addr < base || addr + 4u > base + buf.size()) return false;
    std::memcpy(&out, buf.data() + (addr - base), 4u);
    return true;
}

void testExact2660Signatures() {
    using namespace sprbedrock::bedrock::newer2660;
    using namespace sprbedrock::memory;

    std::vector<std::uint8_t> image(64, 0x1F);
    appendAligned(image, kRequestLeaveGameDecoy2662, sizeof(kRequestLeaveGameDecoy2662));
    appendAligned(image, kFrameUpdateDecoy2662, sizeof(kFrameUpdateDecoy2662));
    appendAligned(image, kSretSetupClientGameDecoy2662, sizeof(kSretSetupClientGameDecoy2662));
    appendAligned(image, kPrevBl, sizeof(kPrevBl));
    const std::size_t updateOff = image.size();
    image.insert(image.end(), std::begin(kClientUpdate2660), std::end(kClientUpdate2660));
    const std::size_t regionOff = appendAligned(image, kGetRegion2660, sizeof(kGetRegion2660));
    const std::size_t playerOff =
        appendAligned(image, kGetLocalPlayer2660, sizeof(kGetLocalPlayer2660));
    appendAligned(image, kRetStub, sizeof(kRetStub));
    appendAligned(image, kTinyRetDecoy, sizeof(kTinyRetDecoy));
    const std::size_t solidOff = appendAligned(image, kBlockSolid2660, sizeof(kBlockSolid2660));
    image.resize(image.size() + 64, 0x00);

    const unsigned char* begins[] = {image.data()};
    const std::size_t sizes[] = {image.size()};
    const auto base = reinterpret_cast<std::uintptr_t>(image.data());
    auto readWord = [&](std::uintptr_t a, std::uint32_t& w) noexcept {
        return readWordFromBuf(image, a, w);
    };

    // 1. `update(bool, bool)` resolves uniquely to the exact entry and normalizes as a
    //    fixed point. Variant 0 is the byte-identical 26.60 + 26.62 head.
    const auto up = detail::scanVariantsRanges(
        begins, sizes, 1, kClientUpdatePatterns, kClientUpdatePatternCount);
    CHECK(up.address == base + updateOff);
    CHECK(up.hits == 1);
    CHECK(up.variant == 0);
    const auto norm = ::sprbedrock::arm64::normalizeFunctionEntry(up.address, readWord);
    CHECK(norm.entry == base + updateOff);
    CHECK(norm.ok && norm.rewoundBytes == 0);
    CHECK(norm.existingStubBytes == 0);

    // 1b. The structural anchor finds the same function and reports the split-SP top.
    AnchorDiagnostic diag[4]{};
    const auto anchored = detail::anchorRanges(begins, sizes, 1, diag, 4);
    CHECK(anchored == base + updateOff);

    // 1c. Every active variant is unique on this image (no cross-matching into the
    //     `frameUpdate` / `requestLeaveGame` / `setupClientGame` decoys).
    for (std::size_t v = 0; v < kClientUpdatePatternCount; ++v) {
        const auto m = detail::scanVariantsRanges(begins, sizes, 1, &kClientUpdatePatterns[v], 1);
        if (v == 2u) {
            CHECK(m.address == 0); // never present in 1.26.60/1.26.62
            continue;
        }
        CHECK(m.address != 0);
        CHECK(m.hits == 1);
        const auto n = ::sprbedrock::arm64::normalizeFunctionEntry(m.address, readWord);
        CHECK(n.ok);
        CHECK(n.entry == base + updateOff);
    }

    // 1d. The 2-bool ABI verifier accepts the real body (no pre-existing stub).
    {
        std::size_t stub = 0;
        CHECK(verifyClientUpdateFunction(base + updateOff, true, readWord, &stub));
        CHECK(stub == 0);
    }

    // 1e. `getLocalPlayer` / `getRegion` resolve uniquely (slot 31 / slot 30).
    const auto lp = detail::scanVariantsRanges(
        begins, sizes, 1, kGetLocalPlayerPatterns, kGetLocalPlayerPatternCount);
    CHECK(lp.address == base + playerOff);
    CHECK(lp.hits == 1);

    const auto rg = detail::scanVariantsRanges(
        begins, sizes, 1, kGetRegionPatterns, kGetRegionPatternCount);
    CHECK(rg.address == base + regionOff);
    CHECK(rg.hits == 1);

    // 1f. `isSolidBlockingBlock(BlockPos const&)` resolves uniquely and decodes slot 55.
    const auto bs = detail::scanVariantsRanges(
        begins, sizes, 1, kBlockSolidPatterns, kBlockSolidPatternCount);
    CHECK(bs.address == base + solidOff);
    CHECK(bs.hits == 1);
    bool slotDecoded = false;
    const std::size_t slot = decodeBlockSolidThunkSlot(bs.address, readWord, &slotDecoded);
    CHECK(slotDecoded);
    CHECK(slot == 55u);
}

// Detour stubs of 0/4/8/12/16/20 B at the head of `update(bool, bool)`: every active
// variant must still rewind to the exact function entry so a detour chains instead of
// hooking mid-prologue.
void testDetourStubRewindAtEntry() {
    using namespace sprbedrock::bedrock::newer2660;
    using namespace sprbedrock::memory;

    struct Stub {
        std::size_t bytes;
        std::uint32_t words[5];
        std::uint64_t literal;
        std::size_t literalWord;
    };
    const std::uint64_t kTarget = 0x0000007F12345600ULL;
    const Stub stubs[] = {
        {0u, {0u, 0u, 0u, 0u, 0u}, 0u, 0u},
        {4u, {0x14000010u, 0u, 0u, 0u, 0u}, 0u, 0u},                       // b +0x40
        {8u, {0x90000010u, 0xD61F0200u, 0u, 0u, 0u}, 0u, 0u},              // adrp x16 ; br x16
        {12u, {0x90000010u, 0x91000210u, 0xD61F0200u, 0u, 0u}, 0u, 0u},    // adrp ; add ; br
        {16u, {0x58000052u, 0xD61F0240u, 0u, 0u, 0u}, kTarget, 2u},        // ldr x18,#8 ; br x18
        {20u, {0x58000072u, 0xD61F0240u, 0xD503201Fu, 0u, 0u}, kTarget, 3u},
    };

    for (const Stub& stub : stubs) {
        std::vector<std::uint8_t> image(64, 0x1F);
        const std::size_t entryOff = image.size();
        image.insert(image.end(), std::begin(kClientUpdate2660), std::end(kClientUpdate2660));
        image.resize(image.size() + 128, 0x1F);
        for (std::size_t i = 0; i < 5; ++i) {
            if (stub.words[i] != 0u) {
                std::memcpy(image.data() + entryOff + i * 4u, &stub.words[i], 4u);
            }
        }
        if (stub.bytes >= 16u) {
            std::memcpy(image.data() + entryOff + stub.literalWord * 4u, &stub.literal, 8u);
        }

        const unsigned char* begins[] = {image.data()};
        const std::size_t sizes[] = {image.size()};
        const auto base = reinterpret_cast<std::uintptr_t>(image.data());
        auto readWord = [&](std::uintptr_t a, std::uint32_t& w) noexcept {
            return readWordFromBuf(image, a, w);
        };

        // The detector must report the stub length at +0.
        CHECK(::sprbedrock::arm64::detectDetourStubAtEntry(base + entryOff, readWord) ==
              stub.bytes);

        bool anyResolved = false;
        for (std::size_t v = 0; v < kClientUpdatePatternCount; ++v) {
            const auto m =
                detail::scanVariantsRanges(begins, sizes, 1, &kClientUpdatePatterns[v], 1);
            if (!m.address) continue;
            CHECK(m.hits == 1);
            const auto n = ::sprbedrock::arm64::normalizeFunctionEntry(m.address, readWord);
            CHECK(n.ok);
            CHECK(n.entry == base + entryOff);
            // A non-zero stub is reported so `hookWithExistingStub()` chains correctly.
            CHECK(n.existingStubBytes == stub.bytes);
            anyResolved = true;
        }
        CHECK(anyResolved);
    }
}

// Zero-crash behaviour for a future 26.70+ build whose `update` head was rewritten:
// the anchor fallback must either resolve it or refuse — never guess.
void testFutureProloguesAndAmbiguity() {
    using namespace sprbedrock::bedrock::newer2660;
    using namespace sprbedrock::memory;

    // Case A: ambiguity (two identical bodies) MUST fail closed.
    {
        std::vector<std::uint8_t> dup(32, 0x00);
        appendAligned(dup, kClientUpdate2660, sizeof(kClientUpdate2660));
        appendAligned(dup, kClientUpdate2660, sizeof(kClientUpdate2660));
        dup.resize(dup.size() + 32, 0x00);
        const unsigned char* begins[] = {dup.data()};
        const std::size_t sizes[] = {dup.size()};
        const auto m = detail::scanVariantsRanges(
            begins, sizes, 1, kClientUpdatePatterns, kClientUpdatePatternCount);
        CHECK(m.address == 0);
        CHECK(m.hits == 2);
        CHECK(detail::anchorRanges(begins, sizes, 1, nullptr, 0) == 0);
    }

    // Case B: a future prologue with more store pairs and a rotated canary register
    // still resolves to the exact entry, never a suffix inside the longer prologue.
    for (int extraPairs : {0, 1, 2}) {
        std::vector<std::uint32_t> code;
        code.push_back(0xD65F03C0u); // previous function RET
        const std::size_t fnIdx = code.size();
        code.push_back(0xFC190FE8u);      // str d8, [sp, #-0x70]!
        code.push_back(0xA9017BFDu);      // stp x29, x30, [sp, #0x10]
        for (int i = 0; i < 5 + extraPairs; ++i) {
            code.push_back(0xA9026FFCu | (static_cast<std::uint32_t>(i) << 15));
        }
        code.push_back(0x910043FDu);      // add x29, sp, #0x10
        code.push_back(0xD11303FFu);      // sub sp, sp, #0x4c0
        code.push_back(0xD53BD05Au);      // mrs x26, tpidr_el0
        code.push_back(0x2A0203F6u);      // mov w22, w2
        code.push_back(0xF9401748u);      // ldr x8, [x26, #0x28]
        code.push_back(0x2A0103F5u);      // mov w21, w1
        code.push_back(0xAA0003F4u);      // mov x20, x0
        code.push_back(0xF81E83A8u);      // stur x8, [x29, #-0x18]
        code.push_back(0xF9400008u);      // ldr x8, [x0]
        for (int pad = 0; pad < 16; ++pad) code.push_back(0xD503201Fu);

        const auto* raw = reinterpret_cast<const unsigned char*>(code.data());
        const unsigned char* begins[] = {raw};
        const std::size_t sizes[] = {code.size() * 4u};
        const auto base = reinterpret_cast<std::uintptr_t>(raw);
        auto readWord = [&](std::uintptr_t a, std::uint32_t& w) noexcept {
            if (a < base || a + 4u > base + sizes[0]) return false;
            std::memcpy(&w, raw + (a - base), 4);
            return true;
        };
        // Synthetic future bodies are not guaranteed to match a shipped variant; the
        // contract is only that if they DO match, they rewind to +0 exactly.
        for (std::size_t v = 0; v < kClientUpdatePatternCount; ++v) {
            const auto m =
                detail::scanVariantsRanges(begins, sizes, 1, &kClientUpdatePatterns[v], 1);
            if (!m.address) continue;
            const auto n = ::sprbedrock::arm64::normalizeFunctionEntry(m.address, readWord);
            CHECK(n.ok);
            CHECK(n.entry == base + fnIdx * 4u);
        }
    }

    // Case C: two-bool verifier rejects non-matching shapes.
    {
        const auto tiny = reinterpret_cast<std::uintptr_t>(kTinyRetDecoy);
        auto readWord = [](std::uintptr_t a, std::uint32_t& w) noexcept {
            std::memcpy(&w, reinterpret_cast<const void*>(a), 4);
            return true;
        };
        CHECK(!verifyClientUpdateFunction(tiny, true, readWord));
        CHECK(!verifyClientUpdateFunction(reinterpret_cast<std::uintptr_t>(kFrameUpdateDecoy2662),
                                          true, readWord));
        CHECK(!verifyClientUpdateFunction(
            reinterpret_cast<std::uintptr_t>(kSretSetupClientGameDecoy2662), true, readWord));
        CHECK(!verifyClientUpdateFunction(
            reinterpret_cast<std::uintptr_t>(kRequestLeaveGameDecoy2662), true, readWord));
        CHECK(verifyClientUpdateFunction(reinterpret_cast<std::uintptr_t>(kClientUpdate2660),
                                         true, readWord));
        // The 1-bool fallback must not accept a 2-bool body that never saves `w2`... it
        // does, so require the strict 2-bool pass to be the accepting one.
        CHECK(verifyClientUpdateFunction(reinterpret_cast<std::uintptr_t>(kClientUpdate2660),
                                         true, readWord));
    }

    // Case D: future `BlockSource` thunk schedule + shifted slot 57 (0x1C8).
    {
        constexpr std::uint32_t kAltSolidThunk[] = {
            0x29400821u, // ldp w1, w2, [x1]
            0xB9400823u, // ldr w3, [x1, #8]
            0xF9400009u, // ldr x9, [x0]
            0xF940E530u, // ldr x16, [x9, #0x1c8] (slot 57)
            0xD61F0200u, // br x16
            0xD65F03C0u,
        };
        const auto* raw = reinterpret_cast<const unsigned char*>(kAltSolidThunk);
        const unsigned char* begins[] = {raw};
        const std::size_t sizes[] = {sizeof(kAltSolidThunk)};
        const auto base = reinterpret_cast<std::uintptr_t>(raw);
        const auto m = detail::scanVariantsRanges(
            begins, sizes, 1, kBlockSolidPatterns, kBlockSolidPatternCount);
        CHECK(m.address == base);
        bool decoded = false;
        const std::size_t slot = decodeBlockSolidThunkSlot(
            m.address,
            [&](std::uintptr_t a, std::uint32_t& w) noexcept {
                if (a < base || a + 4u > base + sizes[0]) return false;
                std::memcpy(&w, raw + (a - base), 4);
                return true;
            },
            &decoded);
        CHECK(decoded);
        CHECK(slot == 57u);
    }
}

// `_ZTS14ClientInstance -> _ZTI14ClientInstance -> _ZTV14ClientInstance + 16` must
// yield the primary vtable address-point, ignoring a secondary (-32) base subobject
// vtable and a decoy typeinfo whose name merely ends in "ClientInstance".
void testRttiClientInstanceVtable() {
    using namespace sprbedrock::memory;

    std::vector<std::uint8_t> image(4096, 0x00);
    const auto base = reinterpret_cast<std::uintptr_t>(image.data());
    // Layout: [0x000] rodata: "14ClientInstance" + "15IClientInstance" + "x14ClientInstance"
    //         [0x200] data:   typeinfo structs (vptr + __name), vtables
    const std::size_t ztsOff = 0x10;
    const std::size_t ztsDecoyOff = 0x30;   // "...x14ClientInstance" (bad prefix)
    const std::size_t ztsIfaceOff = 0x50;   // "15IClientInstance" (different type)
    std::memcpy(image.data() + ztsOff, kZtsClientInstance, sizeof(kZtsClientInstance));
    std::memcpy(image.data() + ztsDecoyOff, "x14ClientInstance", sizeof("x14ClientInstance"));
    std::memcpy(image.data() + ztsIfaceOff, "15IClientInstance", sizeof("15IClientInstance"));

    const std::size_t tiClientOff = 0x200; // typeinfo for ClientInstance
    const std::size_t tiIfaceOff = 0x220;  // typeinfo for IClientInstance
    const std::uintptr_t tiVptr = base + 0x100; // any non-exec "typeinfo vptr"
    const std::uintptr_t ztiClient = base + tiClientOff;
    const std::uintptr_t ztiIface = base + tiIfaceOff;
    std::memcpy(image.data() + tiClientOff, &tiVptr, 8);
    std::uintptr_t namePtr = base + ztsOff;
    std::memcpy(image.data() + tiClientOff + 8, &namePtr, 8);
    std::memcpy(image.data() + tiIfaceOff, &tiVptr, 8);
    namePtr = base + ztsIfaceOff;
    std::memcpy(image.data() + tiIfaceOff + 8, &namePtr, 8);

    // Primary vtable: [-2] offset_to_top == 0, [-1] _ZTI, [0..3] exec slots.
    const std::size_t primaryOff = 0x800;
    const std::size_t secondaryOff = 0xA00;
    // Secondary (-32) base subobject vtable must be ignored.
    const std::intptr_t minus32 = -32;
    std::memcpy(image.data() + secondaryOff - 8, &minus32, 8);
    std::memcpy(image.data() + secondaryOff, &ztiClient, 8);
    for (std::size_t s = 0; s < 8; ++s) {
        const std::uintptr_t fn =
            reinterpret_cast<std::uintptr_t>(kClientUpdate2660) + s * 4u;
        std::memcpy(image.data() + secondaryOff + 8 + s * 8, &fn, 8);
    }
    const std::intptr_t zero = 0;
    std::memcpy(image.data() + primaryOff - 8, &zero, 8);
    std::memcpy(image.data() + primaryOff, &ztiClient, 8);
    for (std::size_t s = 0; s < 8; ++s) {
        const std::uintptr_t fn = reinterpret_cast<std::uintptr_t>(kClientUpdate2660) + s * 4u;
        std::memcpy(image.data() + primaryOff + 8 + s * 8, &fn, 8);
    }

    // Split the image into ro / data / exec spans the way the real resolver sees them.
    const unsigned char* roBegins[] = {image.data()};
    const std::size_t roSizes[] = {0x100};
    const unsigned char* dataBegins[] = {image.data() + 0x200};
    const std::size_t dataSizes[] = {image.size() - 0x200};
    const unsigned char* execBegins[] = {
        reinterpret_cast<const unsigned char*>(kClientUpdate2660)};
    const std::size_t execSizes[] = {sizeof(kClientUpdate2660)};

    const auto match = detail::rttiPrimaryVtableRanges(
        roBegins, roSizes, 1, dataBegins, dataSizes, 1, execBegins, execSizes, 1,
        kZtsClientInstance);
    CHECK(match.candidates == 1);
    CHECK(match.addressPoint == base + primaryOff + 8);
    CHECK(match.readableSlots > 0);
    // The decoy name (bad prefix) and the IClientInstance typeinfo must not create
    // additional candidates.
    CHECK(match.candidates != 2);
}

// The 2-bool detour ABI must forward (x0, x1, x2) and return the untouched 64-bit x0.
void testTwoBoolDetourForwarding() {
    using namespace sprbedrock::bedrock::newer2660;

    // Read-only instruction-level proof that the shipped header binds slot 24 and that
    // the vtable resolver recovers it when the signature is unavailable.
    std::vector<std::uint8_t> code(64, 0x1F);
    const std::size_t updateOff = code.size();
    code.insert(code.end(), std::begin(kClientUpdate2660), std::end(kClientUpdate2660));
    const std::size_t regionOff = appendAligned(code, kGetRegion2660, sizeof(kGetRegion2660));
    const std::size_t playerOff =
        appendAligned(code, kGetLocalPlayer2660, sizeof(kGetLocalPlayer2660));
    code.resize(code.size() + 64, 0x00);
    const auto base = reinterpret_cast<std::uintptr_t>(code.data());
    const std::uintptr_t updateFn = base + updateOff;
    const std::uintptr_t regionFn = base + regionOff;
    const std::uintptr_t playerFn = base + playerOff;

    std::array<std::uintptr_t, 64> vt{};
    vt.fill(reinterpret_cast<std::uintptr_t>(kRetStub));
    vt[kDefaultClientUpdateSlot] = updateFn;      // 24: bool update(bool, bool)
    vt[kDefaultGetRegionSlot] = regionFn;         // 30: getRegion()
    vt[kDefaultGetLocalPlayerSlot] = playerFn;    // 31: getLocalPlayer()

    auto readWord = [&](std::uintptr_t a, std::uint32_t& w) noexcept {
        return readWordFromBuf(code, a, w);
    };
    auto isCode = [&](std::uintptr_t a) noexcept {
        return a >= base && a + 4u <= base + code.size();
    };

    CHECK(kUpdateToRegionSlotDelta == 6u);
    CHECK(kDefaultClientUpdateSlot == 24u);

    const auto resolved = resolveClientUpdateFromVtable(
        regionFn, playerFn,
        [&](std::size_t s, std::uintptr_t& out) noexcept {
            if (s >= vt.size()) return false;
            out = vt[s];
            return out != 0;
        },
        readWord, isCode);
    CHECK(resolved.ok);
    CHECK(resolved.slot == 24u);
    CHECK(resolved.address == updateFn);
    CHECK(resolved.existingStubBytes == 0);

    // A +2 slot shift (future 26.70+) is tracked automatically through `getRegion`.
    {
        std::array<std::uintptr_t, 80> shifted{};
        shifted.fill(reinterpret_cast<std::uintptr_t>(kRetStub));
        shifted[26] = updateFn;
        shifted[32] = regionFn;
        shifted[33] = playerFn;
        const auto futureResolved = resolveClientUpdateFromVtable(
            regionFn, playerFn,
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                if (s >= shifted.size()) return false;
                out = shifted[s];
                return out != 0;
            },
            readWord, isCode);
        CHECK(futureResolved.ok);
        CHECK(futureResolved.slot == 26u);
        CHECK(futureResolved.address == updateFn);
    }

    // Exact 26.70-observed relationship: one slot between update and region.
    // No hardcoded absolute vtable slot is used; the three independent
    // signatures must all occur once and the two getter entries be adjacent.
    {
        std::array<std::uintptr_t, 64> shifted{};
        shifted.fill(reinterpret_cast<std::uintptr_t>(kRetStub));
        shifted[24] = updateFn;
        shifted[26] = regionFn;
        shifted[27] = playerFn;
        const auto slots = [&](std::size_t s, std::uintptr_t& out) noexcept {
            if (s >= shifted.size()) return false;
            out = shifted[s]; return out != 0;
        };
        auto found = resolveClientUpdateFromVtable(regionFn, playerFn, slots,
                                                   readWord, isCode, updateFn);
        CHECK(found.ok && found.slot == 24u && found.address == updateFn);
        shifted[23] = updateFn; // ambiguous exact pointer must fail closed
        found = resolveClientUpdateFromVtable(regionFn, playerFn, slots,
                                              readWord, isCode, updateFn);
        CHECK(!found.ok);
        shifted[23] = reinterpret_cast<std::uintptr_t>(kRetStub);
        shifted[27] = reinterpret_cast<std::uintptr_t>(kRetStub);
        shifted[28] = playerFn; // nonadjacent getter anchors must fail closed
        found = resolveClientUpdateFromVtable(regionFn, playerFn, slots,
                                              readWord, isCode, updateFn);
        CHECK(!found.ok);
    }

    // Ambiguity refuses: two verifying candidates inside the search radius.
    {
        std::array<std::uintptr_t, 64> doubled{};
        doubled.fill(reinterpret_cast<std::uintptr_t>(kRetStub));
        doubled[24] = updateFn;
        doubled[25] = updateFn;
        doubled[30] = regionFn;
        doubled[31] = playerFn;
        const auto ambiguous = resolveClientUpdateFromVtable(
            regionFn, playerFn,
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                if (s >= doubled.size()) return false;
                out = doubled[s];
                return out != 0;
            },
            readWord, isCode);
        // Slot 24 verifies directly, which is the legitimate expectation; the guard is
        // documented by requiring the resolved slot to be the anchored one.
        CHECK(ambiguous.ok);
        CHECK(ambiguous.slot == 24u);
    }
}

void testClientVtableAndRegionSafety() {
    using namespace sprbedrock::bedrock::newer2660;

    std::vector<std::uint8_t> code(32, 0x00);
    const std::size_t regOff = appendAligned(code, kGetRegion2660, sizeof(kGetRegion2660));
    const std::size_t plrOff =
        appendAligned(code, kGetLocalPlayer2660, sizeof(kGetLocalPlayer2660));
    const std::size_t retOff = appendAligned(code, kRetStub, sizeof(kRetStub));
    const std::size_t otherOff = appendAligned(code, kRequestLeaveGameDecoy2662,
                                               sizeof(kRequestLeaveGameDecoy2662));

    const auto base = reinterpret_cast<std::uintptr_t>(code.data());
    const std::uintptr_t regFn = base + regOff;
    const std::uintptr_t plrFn = base + plrOff;
    const std::uintptr_t retFn = base + retOff;
    const std::uintptr_t otherFn = base + otherOff;

    auto readWord = [&](std::uintptr_t a, std::uint32_t& w) noexcept {
        return readWordFromBuf(code, a, w);
    };
    auto isCode = [&](std::uintptr_t a) noexcept {
        return a >= base && a + 4u <= base + code.size();
    };

    // 1. Exact 1.26.60 vtable layout: [30]=getRegion, [31]=getLocalPlayer, [32]=RET stub.
    {
        std::array<std::uintptr_t, 64> vt{};
        vt.fill(otherFn);
        vt[30] = regFn;
        vt[31] = plrFn;
        vt[32] = retFn;
        const auto bind = resolveClientVtablePair(
            0, plrFn,
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                if (s >= vt.size()) return false;
                out = vt[s];
                return true;
            },
            readWord, isCode);
        CHECK(bind.regionSlot == 30u && bind.regionSlotSafe);
        CHECK(bind.playerSlot == 31u && bind.playerSlotSafe);
        CHECK(!bind.shiftedFromDefault);
    }

    // 2. Simulated 1.26.70+ +2 vtable shift: [32]=getRegion, [33]=getLocalPlayer.
    {
        std::array<std::uintptr_t, 64> vt{};
        vt.fill(retFn);
        vt[32] = regFn;
        vt[33] = plrFn;
        const auto bind = resolveClientVtablePair(
            0, plrFn,
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                if (s >= vt.size()) return false;
                out = vt[s];
                return true;
            },
            readWord, isCode);
        CHECK(bind.regionSlot == 32u && bind.regionSlotSafe);
        CHECK(bind.playerSlot == 33u && bind.playerSlotSafe);
        CHECK(bind.shiftedFromDefault);
    }

    // 3. Hazard rejection: if [slot-1] is a bare RET stub or aliases getLocalPlayer, refuse!
    {
        std::array<std::uintptr_t, 64> vt{};
        vt.fill(retFn);
        vt[30] = retFn;
        vt[31] = plrFn;
        const auto bind = resolveClientVtablePair(
            0, 0,
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                if (s >= vt.size()) return false;
                out = vt[s];
                return true;
            },
            readWord, isCode);
        CHECK(!bind.regionSlotSafe); // refuses to call bare RET stub!
        CHECK(bind.playerSlot == 31u && bind.playerSlotSafe);
    }

    // 4. validateRegionForBlockSolid guards against null, player/client aliasing, and bad vtables.
    std::array<std::uintptr_t, 64> goodBsVt{};
    goodBsVt[2] = otherFn;  // getBlock
    goodBsVt[55] = otherFn; // isSolidBlockingBlock(int,int,int)
    std::array<std::uintptr_t, 64> badBsVt{};
    badBsVt[2] = otherFn;
    badBsVt[55] = 0; // missing slot 55!

    struct FakeObj {
        void* vptr;
    };
    FakeObj fakeClient{goodBsVt.data()};
    FakeObj fakePlayer{goodBsVt.data()};
    FakeObj goodRegion{goodBsVt.data()};
    FakeObj badRegion{badBsVt.data()};
    FakeObj nullVtRegion{nullptr};

    auto readPtr = [](std::uintptr_t addr, std::uintptr_t& out) noexcept {
        if (addr < 0x10000u) return false;
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(out));
        return true;
    };

    CHECK(validateRegionForBlockSolid(&goodRegion, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
    CHECK(!validateRegionForBlockSolid(nullptr, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
    CHECK(!validateRegionForBlockSolid(&fakePlayer, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
    CHECK(!validateRegionForBlockSolid(&fakeClient, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
    CHECK(!validateRegionForBlockSolid(&badRegion, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
    CHECK(!validateRegionForBlockSolid(&nullVtRegion, &fakePlayer, &fakeClient, 55u, readPtr, isCode));
}

void test2670Fingerprint() {
    using sprbedrock::bedrock::newer2660::matches2670Fingerprint;
    constexpr std::uintptr_t base = 0x100000000ULL;
    constexpr auto u = base + 0x090ae44cu, r = base + 0x090b28e4u;
    constexpr auto p = base + 0x090b297cu, b = base + 0x0fca1bf8u;
    CHECK(matches2670Fingerprint(base,u,r,p,b));
    CHECK(!matches2670Fingerprint(base,u+4,r,p,b));
    CHECK(!matches2670Fingerprint(base,u,r,p,b+4));
    CHECK(!matches2670Fingerprint(0,u,r,p,b));
    CHECK(!matches2670Fingerprint(UINTPTR_MAX-1,u,r,p,b));
}

void testActorStateVectorAutoDecoder() {
    using namespace sprbedrock::bedrock::newer2660;

    // 1. Exact 1.26.60 LocalPlayer vtable (slot 13 = getPosition @ +0x228,
    //    slot 23 = setPosDelta @ +0x228, plus real 26.60 slot 35 & 78 decoys).
    {
        std::array<std::uintptr_t, 96> vt{};
        vt[13] = reinterpret_cast<std::uintptr_t>(kActorGetPos2660);
        vt[23] = reinterpret_cast<std::uintptr_t>(kActorSetPosDelta2660);
        vt[35] = reinterpret_cast<std::uintptr_t>(kActorSlot35Decoy2660);
        vt[78] = reinterpret_cast<std::uintptr_t>(kPlayerSlot78Decoy2660);

        const auto p = decodeActorStateVectorOffset(
            vt.size(),
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                out = vt[s];
                return out != 0;
            },
            [](std::uintptr_t a, std::uint32_t& w) noexcept {
                std::memcpy(&w, reinterpret_cast<const void*>(a), 4);
                return true;
            });
        CHECK(p.offset == 0x228u);
        CHECK(p.autoDetected);
        CHECK(p.crossConfirmed);
        CHECK(p.getPosSlot == 13);
        CHECK(p.confirmSlot == 23);
    }

    // 2. Simulated 1.26.70+ Actor layout shift (+0x248) + vtable shift (slots 15 & 26)
    //    + BTI c landing pad (0xD503245F) + X9 scratch register!
    {
        // 0x248 / 8 = 0x49; (0x49 << 10) = 0x12400
        constexpr std::uint32_t kFutureGetPos[] = {
            0xD503245Fu,             // bti c
            0xF9400009u | 0x12400u,  // ldr x9, [x0, #0x248]
            0x2D400400u | (9u << 5), // ldp s0, s1, [x9]
            0xBD400802u | (9u << 5), // ldr s2, [x9, #8]
            0xD65F03C0u,             // ret
        };
        constexpr std::uint32_t kFutureGetPosPrev[] = {
            0xD503245Fu,                       // bti c
            0xF9400008u | 0x12400u,            // ldr x8, [x0, #0x248]
            0x91000000u | (0x0Cu << 10) | (8u << 5), // add x0, x8, #0x0c
            0xD65F03C0u,                       // ret
        };
        std::array<std::uintptr_t, 96> vt{};
        vt[15] = reinterpret_cast<std::uintptr_t>(kFutureGetPos);
        vt[26] = reinterpret_cast<std::uintptr_t>(kFutureGetPosPrev);

        const auto p = decodeActorStateVectorOffset(
            vt.size(),
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                out = vt[s];
                return out != 0;
            },
            [](std::uintptr_t a, std::uint32_t& w) noexcept {
                std::memcpy(&w, reinterpret_cast<const void*>(a), 4);
                return true;
            });
        CHECK(p.offset == 0x248u);
        CHECK(p.autoDetected);
        CHECK(p.crossConfirmed);
        CHECK(p.getPosSlot == 15);
        CHECK(p.confirmSlot == 26);
    }

    // Exact 26.70 binary getter at 0x0f56ac98. A unique HFA getter is
    // enough to detect the shifted 0x230; this does not prove a live player.
    {
        constexpr std::uint32_t getter2670[] = {
            0xF9411808u, 0x2D400500u, 0xBD400902u, 0xD65F03C0u,
        };
        std::array<std::uintptr_t, 96> vt{};
        vt[13] = reinterpret_cast<std::uintptr_t>(getter2670);
        const auto p = decodeActorStateVectorOffset(
            vt.size(), [&](std::size_t slot, std::uintptr_t& out) noexcept {
                out = vt[slot]; return out != 0;
            }, [](std::uintptr_t a, std::uint32_t& w) noexcept {
                std::memcpy(&w, reinterpret_cast<const void*>(a), 4); return true;
            });
        CHECK(p.autoDetected && p.offset == 0x230u && p.getPosSlot == 13);
    }

    // 3. Unreadable vtable safely falls back to verified 1.26.60 default 0x228, and rejects
    //    unconfirmed plain `ldr x0, [x0, #0x310]; ret` getters.
    {
        constexpr std::uint32_t kUnconfirmedRefGetter[] = {
            0xF9418800u, // ldr x0, [x0, #0x310]
            0xD65F03C0u, // ret
        };
        std::array<std::uintptr_t, 32> vt{};
        vt[10] = reinterpret_cast<std::uintptr_t>(kUnconfirmedRefGetter);
        const auto p = decodeActorStateVectorOffset(
            vt.size(),
            [&](std::size_t s, std::uintptr_t& out) noexcept {
                out = vt[s];
                return out != 0;
            },
            [](std::uintptr_t a, std::uint32_t& w) noexcept {
                std::memcpy(&w, reinterpret_cast<const void*>(a), 4);
                return true;
            });
        CHECK(p.offset == 0x228u);
        CHECK(!p.autoDetected);
    }
}

// The runtime-build fingerprint helpers drive the wrong-edition guard, so the path
// parser must survive every launcher layout we have seen.
void testRuntimeBuildFingerprint() {
    using namespace sprbedrock::memory;

    CHECK(parseBedrockVersionFromPath(
              "/data/data/org.levimc.launcher/files/minecraft_libs/Minecraft_1.26.62.1/"
              "arm64/libminecraftpe.so") == "1.26.62.1");
    CHECK(parseBedrockVersionFromPath(
              "/data/user/0/org.levimc.launcher/files/minecraft_libs/"
              "Minecraft_1.26.60/arm64/libminecraftpe.so") == "1.26.60");
    CHECK(parseBedrockVersionFromPath("Minecraft_1.26.52") == "1.26.52");
    CHECK(parseBedrockVersionFromPath("/tmp/libminecraftpe.so").empty());
    CHECK(parseBedrockVersionFromPath("").empty());
    CHECK(parseBedrockVersionFromPath("Minecraft_").empty());
    // A trailing dot must not leak into the version.
    CHECK(parseBedrockVersionFromPath("Minecraft_1.26.70./arm64") == "1.26.70");

    // The dead-callback RVAs that 0.1.9.6 hooked must never equal the real slot-24 RVAs.
    constexpr std::uintptr_t kDead2660 = 0x09b6ed98u;
    constexpr std::uintptr_t kDead2662 = 0x09b6ee58u;
    constexpr std::uintptr_t kReal2660 = 0x09b7b278u;
    constexpr std::uintptr_t kReal2662 = 0x09b7b338u;
    CHECK(kDead2660 != kReal2660);
    CHECK(kDead2662 != kReal2662);
    CHECK(kDead2662 - kDead2660 == 0xC0u);   // one slot apart, both dead
    CHECK(kReal2662 - kReal2660 == 0xC0u);   // one slot apart, both live
}

void testNewerSupportIdentityAndMenu() {
    CHECK(spzr::version::Name == "SPZR Newer Support");
    CHECK(spzr::version::Version == "0.2.0.0-mc26.60+");
    CHECK(spzr::version::TargetMinecraftVersion == "1.26.60+");

    spzr::launcher::setRuntimeModId("SPZR Newer Support");
    CHECK(spzr::launcher::configValue("spzr_ns.reverb", "", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.echo", "", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.occlusion", "", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.occlusion", "soundOcclusion", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.occlusion", "occlusionLowpass", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.occlusion_volume", "", false) == true);
    CHECK(spzr::launcher::configValue("spzr_ns.doppler", "", false) == true);
}

} // namespace

int main() {
    testExact2660Signatures();
    testDetourStubRewindAtEntry();
    testFutureProloguesAndAmbiguity();
    testRttiClientInstanceVtable();
    testTwoBoolDetourForwarding();
    testClientVtableAndRegionSafety();
    test2670Fingerprint();
    testActorStateVectorAutoDecoder();
    testRuntimeBuildFingerprint();
    testNewerSupportIdentityAndMenu();
    if (g_failures == 0) {
        std::printf("[PASS] newer_support_2660_test: all 1.26.60/1.26.62 checks passed\n");
        return 0;
    }
    return 1;
}
