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

// Exact 1.26.60 ClientInstance::update(bool) @ RVA 0x09b6ed98 (preceded by a BL caller tail).
constexpr std::uint8_t kPrevBl[] = {
    0xC6, 0x90, 0x32, 0x95, // bl 0xe8130ac (clean inter-function boundary)
};
constexpr std::uint8_t kClientUpdate2660[] = {
    0xFD, 0x7B, 0xBB, 0xA9, // stp x29, x30, [sp, #-0x50]!
    0xFC, 0x67, 0x01, 0xA9, // stp x28, x25, [sp, #0x10]
    0xF8, 0x5F, 0x02, 0xA9, // stp x24, x23, [sp, #0x20]
    0xF6, 0x57, 0x03, 0xA9, // stp x22, x21, [sp, #0x30]
    0xF4, 0x4F, 0x04, 0xA9, // stp x20, x19, [sp, #0x40]
    0xFD, 0x03, 0x00, 0x91, // mov x29, sp
    0xFF, 0x03, 0x09, 0xD1, // sub sp, sp, #0x240
    0x57, 0xD0, 0x3B, 0xD5, // mrs x23, tpidr_el0  (was x25 = 0x59 in 1.26.52)
    0xF3, 0x03, 0x00, 0xAA, // mov x19, x0
    0xF4, 0x03, 0x01, 0x2A, // mov w20, w1
    0xE8, 0x16, 0x40, 0xF9, // ldr x8, [x23, #0x28]
    0xA8, 0x83, 0x1F, 0xF8, // stur x8, [x29, #-8]
    0x08, 0x00, 0x40, 0xF9, // ldr x8, [x0]
    0x08, 0xB5, 0x42, 0xF9, // ldr x8, [x8, #0x568]
    0x00, 0x01, 0x3F, 0xD6, // blr x8
    0x68, 0x02, 0x40, 0xF9, // ldr x8, [x19]
    0xF5, 0x03, 0x00, 0xAA, // mov x21, x0
    0xE0, 0x03, 0x13, 0xAA, // mov x0, x19
    0x08, 0x75, 0x42, 0xF9, // ldr x8, [x8, #0x4e8]
    0x00, 0x01, 0x3F, 0xD6, // blr x8
};

// Exact 1.26.60 BlockSource slot 50 decoy @ 0x10376870 (identical 5-pair prologue,
// mrs x24,tpidr_el0, but different argument moves).
constexpr std::uint8_t kBlockSourceSlot50Decoy[] = {
    0xFD, 0x7B, 0xBB, 0xA9, 0xFC, 0x67, 0x01, 0xA9, 0xF8, 0x5F, 0x02, 0xA9,
    0xF6, 0x57, 0x03, 0xA9, 0xF4, 0x4F, 0x04, 0xA9, 0xFD, 0x03, 0x00, 0x91,
    0xFF, 0x03, 0x0C, 0xD1, 0x58, 0xD0, 0x3B, 0xD5, 0xF4, 0x03, 0x04, 0xAA,
    0xF6, 0x03, 0x02, 0x2A, 0x08, 0x17, 0x40, 0xF9, 0xF5, 0x03, 0x01, 0xAA,
    0xF3, 0x03, 0x00, 0xAA, 0xA8, 0x83, 0x1F, 0xF8, 0x79, 0x60, 0x40, 0x39,
};

// Exact 1.26.60 ClientInstance::getRegion() @ slot 30 (0x09b7f57c).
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

// Exact 1.26.60 ClientInstance::getLocalPlayer() const @ slot 31 (0x09b7f610).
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

// Exact 1.26.60 ClientInstance slot 32 bare RET stub @ 0x09b7f680.
constexpr std::uint8_t kSlot32RetStub2660[] = {
    0xC0, 0x03, 0x5F, 0xD6, 0xFD, 0x7B, 0xBE, 0xA9,
};

// Exact 1.26.60 ClientInstance slot 38 decoy @ 0x09b8642c.
constexpr std::uint8_t kSlot38Decoy2660[] = {
    0xFF, 0x43, 0x01, 0xD1, 0xFD, 0x7B, 0x03, 0xA9, 0xF4, 0x4F, 0x04, 0xA9,
    0xFD, 0xC3, 0x00, 0x91, 0x54, 0xD0, 0x3B, 0xD5, 0xF3, 0x03, 0x00, 0xAA,
    0xE0, 0x23, 0x00, 0x91, 0x88, 0x16, 0x40, 0xF9, 0x61, 0x42, 0x08, 0x91,
    0xA8, 0x83, 0x1F, 0xF8, 0x1B, 0xA5, 0x32, 0x95, 0xE0, 0x23, 0x00, 0x91,
    0x1A, 0xA5, 0x32, 0x95, 0xA0, 0x00, 0x00, 0x36, 0xE0, 0x23, 0x00, 0x91,
    0x21, 0x00, 0x80, 0x52, 0xBB, 0xB5, 0x88, 0x95, 0x80, 0x01, 0x00, 0xB5,
};

// Exact 1.26.60 ClientInstance::getCameraEntity() near-miss decoy @ slot 41 (0x09b8659c).
constexpr std::uint8_t kSlot41CameraDecoy2660[] = {
    0xFF, 0x43, 0x01, 0xD1, 0xFD, 0x7B, 0x03, 0xA9, 0xF3, 0x23, 0x00, 0xF9,
    0xFD, 0xC3, 0x00, 0x91, 0x53, 0xD0, 0x3B, 0xD5, 0xE8, 0x03, 0x00, 0xAA,
    0xE0, 0x23, 0x00, 0x91, 0x69, 0x16, 0x40, 0xF9, 0x01, 0xA1, 0x08, 0x91,
    0xA9, 0x83, 0x1F, 0xF8, 0xBF, 0xA4, 0x32, 0x95, 0xE0, 0x23, 0x00, 0x91,
    0xBE, 0xA4, 0x32, 0x95, 0xA0, 0x00, 0x00, 0x36, 0xE0, 0x23, 0x00, 0x91,
    0x21, 0x00, 0x80, 0x52, 0x5F, 0xB5, 0x88, 0x95, 0x02, 0x00, 0x00, 0x14,
    0xE0, 0x03, 0x1F, 0xAA, 0x68, 0x16, 0x40, 0xF9, 0xA9, 0x83, 0x5F, 0xF8,
    0x1F, 0x01, 0x09, 0xEB, 0xA1, 0x00, 0x00, 0x54, 0xFD, 0x7B, 0x43, 0xA9,
    0xF3, 0x23, 0x40, 0xF9, 0xFF, 0x43, 0x01, 0x91, 0xC0, 0x03, 0x5F, 0xD6,
};

// Exact 1.26.60 BlockSource::isSolidBlockingBlock(BlockPos const&) @ slot 54 (0x1037352c).
constexpr std::uint8_t kBlockSolid2660[] = {
    0x09, 0x00, 0x40, 0xF9, // ldr x9, [x0]
    0x23, 0x08, 0x40, 0xB9, // ldr w3, [x1, #8]
    0x28, 0x08, 0x40, 0x29, // ldp w8, w2, [x1]
    0x24, 0xDD, 0x40, 0xF9, // ldr x4, [x9, #0x1b8]  (slot 55)
    0xE1, 0x03, 0x08, 0x2A, // mov w1, w8
    0x80, 0x00, 0x1F, 0xD6, // br x4
};

// Exact 1.26.60 Actor/LocalPlayer::getPosition @ slot 13 (0x0fd8e62c) & setPosDelta @ slot 23 (0x0fd9b858).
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
// Exact 1.26.60 Actor slot 35 decoy (`ldr x8,[x0,#0x230]; ldr s0,[x8,#0x18]; ret`).
constexpr std::uint32_t kActorSlot35Decoy2660[] = {
    0xF9411808u, 0xBD401900u, 0xD65F03C0u,
};
// Exact 1.26.60 Player slot 78 decoy (`ldr x8,[x0,#0x590]; ldrb w9,[x8,#0xb0]; ...`).
constexpr std::uint32_t kPlayerSlot78Decoy2660[] = {
    0xF942C808u, 0x3942C109u, 0x34000089u, 0xD65F03C0u,
};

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
    appendAligned(image, kBlockSourceSlot50Decoy, sizeof(kBlockSourceSlot50Decoy));
    const std::size_t prevOff = appendAligned(image, kPrevBl, sizeof(kPrevBl));
    (void)prevOff;
    const std::size_t updateOff = image.size();
    image.insert(image.end(), std::begin(kClientUpdate2660), std::end(kClientUpdate2660));
    const std::size_t regionOff = appendAligned(image, kGetRegion2660, sizeof(kGetRegion2660));
    const std::size_t playerOff =
        appendAligned(image, kGetLocalPlayer2660, sizeof(kGetLocalPlayer2660));
    appendAligned(image, kSlot32RetStub2660, sizeof(kSlot32RetStub2660));
    appendAligned(image, kSlot38Decoy2660, sizeof(kSlot38Decoy2660));
    appendAligned(image, kSlot41CameraDecoy2660, sizeof(kSlot41CameraDecoy2660));
    const std::size_t solidOff = appendAligned(image, kBlockSolid2660, sizeof(kBlockSolid2660));
    image.resize(image.size() + 64, 0x00);

    const unsigned char* begins[] = {image.data()};
    const std::size_t sizes[] = {image.size()};
    const auto base = reinterpret_cast<std::uintptr_t>(image.data());

    // 1. ClientInstance::update resolves uniquely to exact entry & normalizes as fixed point.
    const auto up = detail::scanVariantsRanges(
        begins, sizes, 1, kClientUpdatePatterns, kClientUpdatePatternCount);
    CHECK(up.address == base + updateOff);
    CHECK(up.hits == 1);
    CHECK(up.variant == 3); // exact 1.26.60 5-pair + 0x57 variant
    const auto norm = ::sprbedrock::arm64::normalizeFunctionEntry(
        up.address, [&](std::uintptr_t a, std::uint32_t& w) { return readWordFromBuf(image, a, w); });
    CHECK(norm.entry == base + updateOff);
    CHECK(norm.ok && norm.rewoundBytes == 0);

    // Generalized anchor also resolves 0x57 (`mrs x23, tpidr_el0`) uniquely to exact entry.
    AnchorDiagnostic diag{};
    const auto anchored = detail::anchorRanges(begins, sizes, 1, &diag, 1);
    CHECK(anchored == base + updateOff);
    CHECK(diag.accepted);

    // 2. ClientInstance::getLocalPlayer resolves uniquely and rejects slot 30/38/41 decoys.
    const auto lp = detail::scanVariantsRanges(
        begins, sizes, 1, kGetLocalPlayerPatterns, kGetLocalPlayerPatternCount);
    CHECK(lp.address == base + playerOff);
    CHECK(lp.hits == 1);

    // 3. ClientInstance::getRegion resolves uniquely and rejects slot 31/38/41 decoys.
    const auto rg = detail::scanVariantsRanges(
        begins, sizes, 1, kGetRegionPatterns, kGetRegionPatternCount);
    CHECK(rg.address == base + regionOff);
    CHECK(rg.hits == 1);

    // 4. BlockSource::isSolidBlockingBlock resolves uniquely and decodes slot 55 (0x1B8).
    const auto bs = detail::scanVariantsRanges(
        begins, sizes, 1, kBlockSolidPatterns, kBlockSolidPatternCount);
    CHECK(bs.address == base + solidOff);
    CHECK(bs.hits == 1);
    bool slotDecoded = false;
    const std::size_t slot = decodeBlockSolidThunkSlot(
        bs.address, [&](std::uintptr_t a, std::uint32_t& w) { return readWordFromBuf(image, a, w); },
        &slotDecoded);
    CHECK(slotDecoded);
    CHECK(slot == 55u);
}

void testPreExistingHookAndFuture2670Prologues() {
    using namespace sprbedrock::bedrock::newer2660;
    using namespace sprbedrock::memory;

    // Case A: Another LeviLauncher mod already overwrote the first 16 B of 26.60 update
    // with `LDR X16, #8; BR X16; .quad target`. Generalized anchor still finds entry +0.
    {
        std::vector<std::uint8_t> image(64, 0x1F);
        appendAligned(image, kPrevBl, sizeof(kPrevBl));
        const std::size_t entryOff = image.size();
        image.insert(image.end(), std::begin(kClientUpdate2660), std::end(kClientUpdate2660));
        image.resize(image.size() + 64, 0x00);

        const std::uint32_t ldrX16 = 0x58000050u;
        const std::uint32_t brX16 = 0xD61F0200u;
        const std::uint64_t detourDst = 0x0000007F12345600ULL;
        std::memcpy(image.data() + entryOff + 0, &ldrX16, 4);
        std::memcpy(image.data() + entryOff + 4, &brX16, 4);
        std::memcpy(image.data() + entryOff + 8, &detourDst, 8);

        const unsigned char* begins[] = {image.data()};
        const std::size_t sizes[] = {image.size()};
        const auto base = reinterpret_cast<std::uintptr_t>(image.data());
        const auto direct = detail::scanVariantsRanges(
            begins, sizes, 1, kClientUpdatePatterns, kClientUpdatePatternCount);
        CHECK(direct.address == 0); // prologue overwritten, so direct pattern defers
        const auto anchored = detail::anchorRanges(begins, sizes, 1, nullptr, 0);
        CHECK(anchored == base + entryOff + 16u); // single surviving STP accepted via stub check
        const auto norm = ::sprbedrock::arm64::normalizeFunctionEntry(
            anchored,
            [&](std::uintptr_t a, std::uint32_t& w) noexcept { return readWordFromBuf(image, a, w); });
        CHECK(norm.ok && norm.entry == base + entryOff && norm.rewoundBytes == 16u);
    }

    // Case B: Simulated 1.26.70+ prologues with PACIASP + 7 STP pairs + mrs x21 (0x55),
    // and 4 STP pairs + mrs x26 (0x5A). Never suffix-matches +4 inside longer prologue!
    for (int pairCount : {4, 6, 7, 8}) {
        std::vector<std::uint32_t> code;
        code.push_back(0xD65F03C0u); // previous function RET
        const std::size_t fnIdx = code.size();
        code.push_back(0xD503233Fu); // paciasp
        code.push_back(0xA9BA7BFDu); // stp x29, x30, [sp, #-0x60]!
        for (int i = 1; i < pairCount; ++i) {
            code.push_back(0xA9014FF4u | (static_cast<std::uint32_t>(i) << 15));
        }
        code.push_back(0x910003FDu); // mov x29, sp
        code.push_back(0xD10A03FFu); // sub sp, sp, #0x280
        // Rotate TPIDR_EL0 register across x21 (0x55), x24 (0x58), x26 (0x5A), x28 (0x5C)
        const std::uint32_t mrsReg = static_cast<std::uint32_t>(16 + pairCount + 1);
        code.push_back(0xD53BD040u | mrsReg);
        code.push_back(0xAA0003F3u); // mov x19, x0
        code.push_back(0x2A0103F4u); // mov w20, w1
        code.push_back(0xF9401408u | (mrsReg << 5)); // ldr x8, [xMrs, #0x28]
        code.push_back(0xF81F83A8u); // stur x8, [x29, #-8]
        code.push_back(0xF9400008u); // ldr x8, [x0]
        code.push_back(0xF942C508u); // ldr x8, [x8, #0x588] (shifted vtable call!)
        code.push_back(0xD63F0100u); // blr x8
        for (int pad = 0; pad < 16; ++pad) code.push_back(0xD503201Fu);

        const auto* raw = reinterpret_cast<const unsigned char*>(code.data());
        const unsigned char* begins[] = {raw};
        const std::size_t sizes[] = {code.size() * 4u};
        const auto base = reinterpret_cast<std::uintptr_t>(raw);
        const auto m = detail::scanVariantsRanges(
            begins, sizes, 1, kClientUpdatePatterns, kClientUpdatePatternCount);
        CHECK(m.address == base + (fnIdx + 1) * 4u); // matched exact STP #0, never STP #1!
        const auto norm = ::sprbedrock::arm64::normalizeFunctionEntry(
            m.address, [&](std::uintptr_t a, std::uint32_t& w) noexcept {
                if (a < base || a + 4u > base + sizes[0]) return false;
                std::memcpy(&w, raw + (a - base), 4);
                return true;
            });
        CHECK(norm.entry == base + fnIdx * 4u); // rewound onto PACIASP cleanly!
    }

    // Case C: Ambiguous duplicate ClientInstance::update MUST fail closed (address == 0).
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

    // Case D: Future BlockSolid thunk schedule + shifted slot 57 (0x1C8).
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

void testClientVtableAndRegionSafety() {
    using namespace sprbedrock::bedrock::newer2660;

    std::vector<std::uint8_t> code(32, 0x00);
    const std::size_t regOff = appendAligned(code, kGetRegion2660, sizeof(kGetRegion2660));
    const std::size_t plrOff =
        appendAligned(code, kGetLocalPlayer2660, sizeof(kGetLocalPlayer2660));
    const std::size_t retOff = appendAligned(code, kSlot32RetStub2660, sizeof(kSlot32RetStub2660));
    const std::size_t otherOff = appendAligned(code, kSlot38Decoy2660, sizeof(kSlot38Decoy2660));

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

void testNewerSupportIdentityAndMenu() {
    CHECK(spzr::version::Name == "SPZR Newer Support");
    CHECK(spzr::version::Version == "0.1.9.6-mc26.60+");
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
    testPreExistingHookAndFuture2670Prologues();
    testClientVtableAndRegionSafety();
    testActorStateVectorAutoDecoder();
    testNewerSupportIdentityAndMenu();
    if (g_failures == 0) {
        std::printf("[PASS] newer_support_2660_test: all 1.26.60+ checks passed\n");
        return 0;
    }
    return 1;
}
