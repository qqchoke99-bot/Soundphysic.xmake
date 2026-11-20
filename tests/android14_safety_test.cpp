// Regression suite for SPZR 0.1.8.9 Android 14 main-menu & world-entry safety fixes:
//   1. spzr::mem::safeRead* uses seccomp-safe nonblocking pipes (zero SYS_process_vm_readv),
//      reads valid stack/heap/struct memory cleanly across threads, and rejects nullptr,
//      guard-page addresses, misaligned addresses, PROT_NONE mappings, and page-boundary
//      straddles without raising SIGSEGV, SIGBUS, or SIGSYS.
//   2. arm64::normalizeFunctionEntry handles pre-index STP, 7-STP suffix matches, leading
//      SUB SP (single and pair), leading SIMD STP, leading PACIASP, leading BTI c, and
//      fails closed on orphan mid-prologue stores.
//   3. arm64::relocateWindow rejects conditional/direct branches whose target lands inside
//      the overwritten 16-byte detour patch window.
//   4. BedrockBlockWorld clamps Y queries strictly to [-64, 320) without invoking the
//      native BlockSource callback on out-of-height coordinates.
//   5. FmodChannelTap & FmodSourceOcclusion pass full 1024-frame Android mix blocks
//      through bit-exact (no truncation at kMaxFrames=512) and reject non-positive channel
//      counts cleanly.

#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "bedrock/Arm64Prologue.hpp"
#include "bedrock/Arm64Reloc.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/GamePosition.hpp"
#include "spzr/SafeRead.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[android14_safety] FAIL: %s\n", what);
    }
}

struct FakeActor {
    std::uint8_t pad[0x208]{};
    void* stateVector = nullptr;
};

void testSafeRead() {
    using namespace spzr::mem;

    // Basic stack + struct field read (Actor + 0x208 -> GamePosition).
    sprbedrock::bedrock::GamePosition pos{123.5f, 68.0f, -442.25f};
    FakeActor actor{};
    actor.stateVector = &pos;

    void* comp = nullptr;
    expect(safeReadField(&actor, 0x208, comp) && comp == &pos,
           "safeReadField reads Actor +0x208 component pointer");

    sprbedrock::bedrock::GamePosition readPos{};
    expect(safeReadValue(comp, readPos) &&
               readPos.x == 123.5f && readPos.y == 68.0f && readPos.z == -442.25f,
           "safeReadValue copies GamePosition verbatim");

    // Reject null, zero-page, misaligned, kernel-half, and oversized reads.
    std::uint64_t dummy = 0xDEADBEEFCAFEBABEULL;
    expect(!safeReadValue<std::uint64_t>(nullptr, dummy), "nullptr rejected");
    expect(!safeReadValue<std::uint64_t>(reinterpret_cast<const void*>(0x1000ULL), dummy),
           "guard page 0x1000 rejected");
    expect(!safeReadValue<std::uint64_t>(
               reinterpret_cast<const std::uint8_t*>(&dummy) + 1, dummy),
           "misaligned 8-byte read rejected");
    expect(!safeRead(&pos, &readPos, kMaxSafeReadBytes + 1),
           "oversized single read rejected");
    expect(!plausibleCodePointer(nullptr), "null code pointer rejected");
    expect(!plausibleCodePointer(reinterpret_cast<const void*>(0x400ULL)),
           "low code pointer rejected");
    expect(plausibleCodePointer(reinterpret_cast<const void*>(&testSafeRead)),
           "real function pointer accepted");

    // Fault-isolation against PROT_NONE page and valid->PROT_NONE page boundary.
    const long pageSize = ::sysconf(_SC_PAGESIZE);
    expect(pageSize >= 4096, "positive OS page size");
    if (pageSize >= 4096) {
        const auto page = static_cast<std::size_t>(pageSize);
        void* region = ::mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        expect(region != MAP_FAILED, "two-page test mapping allocated");
        if (region != MAP_FAILED) {
            auto* bytes = static_cast<std::uint8_t*>(region);
            std::memset(bytes, 0x5A, page);
            expect(::mprotect(bytes + page, page, PROT_NONE) == 0,
                   "second page marked PROT_NONE");

            // Read inside PROT_NONE page must return false with zero signal.
            std::uint64_t out = 0;
            expect(!safeRead(bytes + page, &out, sizeof(out)),
                   "PROT_NONE page fails cleanly without signal");
            expect(!safeRead(bytes + page + 64, &out, sizeof(out)),
                   "PROT_NONE interior offset fails cleanly without signal");

            // Read straddling the valid -> PROT_NONE boundary must fail and leave
            // the thread-local probe pipe completely drained for subsequent reads.
            std::uint8_t straddle[32]{};
            expect(!safeRead(bytes + page - 8, straddle, sizeof(straddle)),
                   "page-boundary straddle into PROT_NONE fails cleanly");

            // Read right up to the end of the readable first page must still succeed
            // with exact data (proving no leftover bytes remained in the pipe).
            bytes[page - 4] = 0x11;
            bytes[page - 3] = 0x22;
            bytes[page - 2] = 0x33;
            bytes[page - 1] = 0x44;
            std::uint8_t tail[4]{};
            expect(safeRead(bytes + page - 4, tail, sizeof(tail)) &&
                       tail[0] == 0x11 && tail[1] == 0x22 &&
                       tail[2] == 0x33 && tail[3] == 0x44,
                   "subsequent valid read after EFAULT/partial-write is uncorrupted");

            // Unmapped page (after munmap) must also fail cleanly.
            ::munmap(bytes + page, page);
            expect(!safeRead(bytes + page, &out, sizeof(out)),
                   "unmapped page fails cleanly without signal");

            // Multi-threaded probe exercise (distinct thread_local pipes).
            std::atomic<int> workerOk{0};
            std::thread t1([&] {
                std::uint64_t bad = 0;
                std::uint8_t good[4]{};
                if (!safeRead(bytes + page, &bad, sizeof(bad)) &&
                    safeRead(bytes + page - 4, good, sizeof(good)) &&
                    good[0] == 0x11 && good[3] == 0x44) {
                    workerOk.fetch_add(1);
                }
            });
            std::thread t2([&] {
                sprbedrock::bedrock::GamePosition p{};
                if (safeReadValue(&pos, p) && p.y == 68.0f) {
                    workerOk.fetch_add(1);
                }
            });
            t1.join();
            t2.join();
            expect(workerOk.load() == 2, "multi-threaded safeRead probes succeed cleanly");

            ::munmap(bytes, page);
        }
    }
}

void testArm64PrologueEntry() {
    using namespace sprbedrock::arm64;

    auto runCase = [](const std::vector<std::uint32_t>& words, std::size_t matchIndex) {
        constexpr std::uintptr_t kBase = 0x100000u;
        auto reader = [&](std::uintptr_t addr, std::uint32_t& out) noexcept -> bool {
            if (addr < kBase) return false;
            const std::size_t idx = (addr - kBase) / 4u;
            if (idx >= words.size()) return false;
            out = words[idx];
            return true;
        };
        return std::make_pair(
            normalizeFunctionEntry(kBase + matchIndex * 4u, reader), kBase);
    };

    // Real AArch64 prologue encodings:
    constexpr std::uint32_t kRet            = 0xD65F03C0u; // ret (prior fn tail)
    constexpr std::uint32_t kStpFpLrPre60   = 0xA9BA7BFDu; // stp x29, x30, [sp, #-0x60]!
    constexpr std::uint32_t kStpFpLrPre70   = 0xA9B97BFDu; // stp x29, x30, [sp, #-0x70]!
    constexpr std::uint32_t kStpD9D8Pre70   = 0x6DB923E9u; // stp d9, d8, [sp, #-0x70]!
    constexpr std::uint32_t kSubSp160       = 0xD10583FFu; // sub sp, sp, #0x160
    constexpr std::uint32_t kSubSpPage      = 0xD14007FFu; // sub sp, sp, #1, lsl #12
    constexpr std::uint32_t kStpFpLrOff00   = 0xA9007BFDu; // stp x29, x30, [sp, #0x0]
    constexpr std::uint32_t kStp2827Off10   = 0xA9016FFCu; // stp x28, x27, [sp, #0x10]
    constexpr std::uint32_t kStp2625Off20   = 0xA90267FAu; // stp x26, x25, [sp, #0x20]
    constexpr std::uint32_t kStpD9D8Off10   = 0x6D0123E9u; // stp d9, d8, [sp, #0x10]

    // 1. Canonical 1.26.52 6-STP pre-index entry: keep matched verbatim.
    {
        auto [res, base] = runCase({kRet, kStpFpLrPre60, kStp2827Off10, kStp2625Off20}, 1);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 0,
               "canonical pre-index STP stays at exact entry");
    }
    // 2. Leading BTI c before pre-index STP: keep pre-index STP so landing pad survives.
    {
        auto [res, base] = runCase({kRet, kBtiC, kStpFpLrPre60, kStp2827Off10}, 2);
        expect(res.ok && res.entry == base + 8u && res.rewoundBytes == 0,
               "leading BTI c left intact ahead of hook");
    }
    // 3. Leading PACIASP before pre-index STP: rewind 4B to include PACIASP.
    {
        auto [res, base] = runCase({kRet, kPaciasp, kStpFpLrPre60, kStp2827Off10}, 2);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 4,
               "leading PACIASP included in hooked prologue");
    }
    // 4. 7-STP prologue matched one word late: rewind 4B to frame-opening pre-index STP.
    {
        auto [res, base] = runCase({kRet, kStpFpLrPre70, kStp2827Off10, kStp2625Off20}, 2);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 4,
               "suffix match inside 7-STP prologue rewinds to true entry");
    }
    // 5. SUB SP + signed-offset STPs: rewind 4B to SUB SP.
    {
        auto [res, base] = runCase({kRet, kSubSp160, kStpFpLrOff00, kStp2827Off10}, 2);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 4,
               "SUB SP + signed-offset STP rewinds to SUB SP");
    }
    // 6. Two-instruction large-frame SUB SP + SIMD save + GPR STP: rewind 12B.
    {
        auto [res, base] = runCase(
            {kRet, kSubSpPage, kSubSp160, kStpD9D8Off10, kStp2827Off10}, 4);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 12,
               "paired SUB SP + SIMD save rewinds to first SUB SP");
    }
    // 7. SIMD pre-index opener + signed-offset GPR STPs: rewind 4B.
    {
        auto [res, base] = runCase({kRet, kStpD9D8Pre70, kStp2827Off10, kStp2625Off20}, 2);
        expect(res.ok && res.entry == base + 4u && res.rewoundBytes == 4,
               "SIMD pre-index opener rewinds cleanly");
    }
    // 8. Orphan signed-offset STP preceded by RET: fail closed.
    {
        auto [res, base] = runCase({kRet, kStp2827Off10, kStp2625Off20}, 1);
        (void)base;
        expect(!res.ok, "orphan signed-offset SP store fails closed");
    }

    // Exact 1.26.52 device words observed at 0x6e514676b4 (+0x10 inside
    // ClientInstance::update when +0x00..+0x0F was already hooked):
    constexpr std::uint32_t kStp2221Off40 = 0xA90457F6u; // stp x22, x21, [sp, #0x40]
    constexpr std::uint32_t kStp2019Off50 = 0xA9054FF4u; // stp x20, x19, [sp, #0x50]
    constexpr std::uint32_t kMovX29Sp     = 0x910003FDu; // mov x29, sp
    constexpr std::uint32_t kSubSp4b0     = 0xD112C3FFu; // sub sp, sp, #0x4b0
    constexpr std::uint64_t kOtherDetour  = 0x0000006E88123450ULL;
    constexpr auto kDetourLo = static_cast<std::uint32_t>(kOtherDetour & 0xFFFFFFFFu);
    constexpr auto kDetourHi = static_cast<std::uint32_t>(kOtherDetour >> 32);

    // 9. EXACT verbatim Android 14 device words from LeviLauncher logcat:
    //    matched=0x709ce196b4,
    //    prev=[58000052 d61f0240 aae8cff0 b4000073] (Scudo 0xb4 TBI-tagged GlossHook stub!),
    //    words=[a90457f6 a9054ff4 910003fd d112c3ff].
    //    Must rewind exactly 16B to true entry 0x709ce196a4 with existingStubBytes=16.
    {
        constexpr std::uintptr_t kRealBase = 0x709CE196A0ULL; // ret at -4, entry at ...6a4
        const std::vector<std::uint32_t> img = {
            kRet,
            0x58000052u, 0xD61F0240u, 0xAAE8CFF0u, 0xB4000073u, // exact device prev[]
            kStp2221Off40, kStp2019Off50, kMovX29Sp, kSubSp4b0, // exact device words[]
        };
        auto reader = [&](std::uintptr_t addr, std::uint32_t& out) noexcept -> bool {
            if (addr < kRealBase) return false;
            const std::size_t idx = static_cast<std::size_t>((addr - kRealBase) / 4u);
            if (idx >= img.size()) return false;
            out = img[idx];
            return true;
        };
        const auto res = normalizeFunctionEntry(0x709CE196B4ULL, reader);
        expect(res.ok && res.entry == 0x709CE196A4ULL &&
                   res.rewoundBytes == 16u && res.existingStubBytes == 16u,
               "exact Android 14 Scudo 0xb4 GlossHook stub rewinds 0x709ce196b4 -> 0x709ce196a4");

        // Also verify Arm64Reloc handles the Scudo 0xb4-tagged stub verbatim.
        std::vector<std::uint32_t> relocOut;
        const auto reloc = relocateWindow(
            reinterpret_cast<const unsigned char*>(&img[1]), 0x709CE196A4ULL, 16, relocOut);
        expect(reloc.ok && reloc.selfContainedJump && relocOut.size() == 4 &&
                   relocOut[2] == 0xAAE8CFF0u && relocOut[3] == 0xB4000073u,
               "Arm64Reloc preserves Scudo 0xb4-tagged 16B GlossHook stub verbatim");
    }

    // 10. GlossHook 16B JumpRet (`ldr x18, #8; ret x18; .quad dest`) + Dobby X17 + SPZR X16.
    for (unsigned rt : {16u, 17u, 18u}) {
        for (std::uint32_t jmpOp : {0xD61F0000u, 0xD65F0000u}) {
            auto [res, base] = runCase({
                kRet,
                0x58000040u | rt, jmpOp | (rt << 5), kDetourLo, kDetourHi,
                kStp2221Off40, kStp2019Off50, kMovX29Sp, kSubSp4b0,
            }, 5);
            expect(res.ok && res.entry == base + 4u &&
                       res.rewoundBytes == 16u && res.existingStubBytes == 16u,
                   "16B LDR+BR/RET detour stub rewinds cleanly to true entry");
        }
    }

    // 11. 16B MOVZ / MOVK#16 / MOVK#32 / BR X16 detour stub.
    {
        constexpr unsigned rt = 16u;
        const std::uint32_t movz = 0xD2800000u | (static_cast<std::uint32_t>((kOtherDetour >> 0) & 0xFFFFu) << 5) | rt;
        const std::uint32_t movk1 = 0xF2A00000u | (static_cast<std::uint32_t>((kOtherDetour >> 16) & 0xFFFFu) << 5) | rt;
        const std::uint32_t movk2 = 0xF2C00000u | (static_cast<std::uint32_t>((kOtherDetour >> 32) & 0xFFFFu) << 5) | rt;
        const std::uint32_t br = 0xD61F0000u | (rt << 5);
        auto [res, base] = runCase({
            kRet, movz, movk1, movk2, br,
            kStp2221Off40, kStp2019Off50, kMovX29Sp, kSubSp4b0,
        }, 5);
        expect(res.ok && res.entry == base + 4u &&
                   res.rewoundBytes == 16u && res.existingStubBytes == 16u,
               "16B MOVZ/MOVK/MOVK/BR detour stub rewinds cleanly to true entry");
    }

    // 12. GlossHook 4B near-branch `B island` at +0x00 before [SP,#0x10].
    {
        auto [res, base] = runCase({
            kRet, encodeB(0x4000), kStp2827Off10, kStp2625Off20, kStp2221Off40,
        }, 2);
        expect(res.ok && res.entry == base + 4u &&
                   res.rewoundBytes == 4u && res.existingStubBytes == 4u,
               "4B near-branch detour at entry rewinds 4B with existingStubBytes=4");
    }

    // 13. Safety: in-function `B` ahead of high-offset [SP,#0x40] MUST fail closed.
    {
        auto [res, base] = runCase({
            kRet, encodeB(0x4000), kStp2221Off40, kStp2019Off50,
        }, 2);
        (void)base;
        expect(!res.ok, "in-function B before [SP,#0x40] fails closed");
    }

    // 14. Safety: broken mid-prologue 16B hook installed AFTER STP [SP,#-0x60]! MUST fail closed.
    {
        auto [res, base] = runCase({
            kRet, kStpFpLrPre60,
            0x58000052u, 0xD61F0240u, kDetourLo, kDetourHi,
            kStp2019Off50, kMovX29Sp,
        }, 6);
        (void)base;
        expect(!res.ok, "mid-prologue 16B detour after frame opener fails closed");
    }

    // 15. Safety: 16B stub with non-canonical kernel/garbage address MUST fail closed.
    {
        auto [res, base] = runCase({
            kRet,
            0x58000052u, 0xD61F0240u, 0x12345678u, 0xFFFF0000u,
            kStp2221Off40, kStp2019Off50,
        }, 5);
        (void)base;
        expect(!res.ok, "16B stub with non-canonical target address fails closed");
    }

    // 16. Scheduled non-branching ADRP inside unhooked callee-save prologue rewinds safely.
    {
        auto [res, base] = runCase({
            kRet, kStpFpLrPre60, encodeAdrp(8, 4), kStp2221Off40, kStp2019Off50, kMovX29Sp,
        }, 3);
        expect(res.ok && res.entry == base + 4u &&
                   res.rewoundBytes == 8u && res.existingStubBytes == 0u,
               "scheduled ADRP inside unhooked prologue rewinds to STP [SP,#-0x60]!");
    }
}

void testArm64IntraWindowBranchGuard() {
    using namespace sprbedrock::arm64;

    // cbz x0, +8 ; b +0x100 ; movz w0, #36 ; ret -> target +8 is INSIDE [0, 16)!
    {
        const std::uint32_t words[4] = {
            encodeCbz(0, 8, true),
            encodeB(0x100),
            0x52800480u,
            0xD65F03C0u,
        };
        std::vector<std::uint32_t> out;
        const auto res = relocateWindow(reinterpret_cast<const unsigned char*>(words),
                                        0x200000u, 16, out);
        expect(!res.ok, "CBZ jumping into overwritten 16B stub is refused");
    }
    // cbz x0, +16 ; nop ; nop ; b +0x100 -> target +16 is PAST [0, 16), safe!
    {
        const std::uint32_t words[4] = {
            encodeCbz(0, 16, true),
            kNop,
            kNop,
            encodeB(0x100),
        };
        std::vector<std::uint32_t> out;
        const auto res = relocateWindow(reinterpret_cast<const unsigned char*>(words),
                                        0x200000u, 16, out);
        expect(res.ok && !res.selfContainedJump &&
                   res.displacedBytes == 16 && res.relocatedPcRelative == 2,
               "CBZ jumping to +16 boundary relocates cleanly");
    }
    // Existing GlossHook 16B stub whose literal low word resembles a SIMD literal load
    // (`0x1C001230`) still relocates cleanly as a 4-word self-contained jump.
    {
        const std::uint32_t words[4] = {
            0x58000052u, 0xD61F0240u, 0x1C001230u, 0x0000006Eu,
        };
        std::vector<std::uint32_t> out;
        const auto res = relocateWindow(reinterpret_cast<const unsigned char*>(words),
                                        0x6E514676A4ULL, 16, out);
        expect(res.ok && res.selfContainedJump && res.displacedBytes == 16 &&
                   out.size() == 4 && out[0] == words[0] && out[1] == words[1] &&
                   out[2] == words[2] && out[3] == words[3],
               "existing 16B GlossHook stub relocates verbatim without decoding literal data");
    }
    // Existing 4B `B` hook followed by signed-offset STP is refused by 16B fallback.
    {
        const std::uint32_t words[4] = {
            encodeB(0x4000), 0xA9016FFCu, 0xA90267FAu, 0xA9035FF8u,
        };
        std::vector<std::uint32_t> out;
        const auto res = relocateWindow(reinterpret_cast<const unsigned char*>(words),
                                        0x6E514676A4ULL, 16, out);
        expect(!res.ok, "existing 4B branch hook refused by raw 16B fallback");
    }
}

void testWorldHeightBounds() {
    static std::atomic<int> calls{0};
    auto solidFn = +[](void*, const std::int32_t* p) -> bool {
        calls.fetch_add(1, std::memory_order_relaxed);
        return p[1] == -64 || p[1] == 319;
    };

    int fakeRegion = 1;
    sprbedrock::bedrock::BedrockBlockWorld world;
    world.bind(&fakeRegion, solidFn, std::this_thread::get_id(), 0.85f);

    calls.store(0);
    expect(!world.raycast({0.5, 320.5, 0.5}, {0.5, 448.5, 0.5}, nullptr).hit,
           "upward ray above Y=320 misses cleanly");
    expect(calls.load() == 0, "native BlockSource never called at or above Y=320");

    expect(!world.raycast({0.5, -64.5, 0.5}, {0.5, -128.5, 0.5}, nullptr).hit,
           "downward ray below Y=-64 misses cleanly");
    expect(calls.load() == 0, "native BlockSource never called below Y=-64");

    expect(world.raycast({0.5, -63.5, 0.5}, {0.5, -64.5, 0.5}, nullptr).hit,
           "bedrock floor at Y=-64 hits normally");
    expect(world.raycast({0.5, 318.5, 0.5}, {0.5, 319.5, 0.5}, nullptr).hit,
           "build-limit ceiling at Y=319 hits normally");
}

void testFmodDspEdgeCases() {
    using GetSystemFn = void* (*)();
    using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);

    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    expect(lib != nullptr, "fake FMOD library loaded");
    if (!lib) return;

    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(lib, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(lib, "fakeFmodProcess"));
    expect(getSystem != nullptr && process != nullptr, "fake FMOD exports present");
    if (!getSystem || !process) {
        dlclose(lib);
        return;
    }

    // 1. FmodChannelTap must copy all 1024 stereo frames (exceeds kMaxFrames=512).
    constexpr unsigned int kAndroidFrames = 1024;
    constexpr int kChannels = 2;
    std::vector<float> in(kAndroidFrames * kChannels);
    std::vector<float> out(kAndroidFrames * kChannels, -99.0f);
    for (std::size_t i = 0; i < in.size(); ++i) {
        in[i] = std::sin(static_cast<float>(i) * 0.03f) * 0.5f;
    }

    void* chTap = reinterpret_cast<void*>(0x7001);
    const std::uint32_t tapId =
        sprbedrock::audio::FmodChannelTap::attach(getSystem(), chTap, nullptr);
    expect(tapId != 0, "FmodChannelTap attached");
    expect(process(in.data(), out.data(), kAndroidFrames, kChannels) == 0,
           "FmodChannelTap processes 1024-frame stereo block");
    bool exactMatch = true;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (out[i] != in[i]) {
            exactMatch = false;
            break;
        }
    }
    expect(exactMatch, "FmodChannelTap preserves all 1024 stereo dry frames verbatim");
    expect(process(in.data(), out.data(), 64, 0) != 0,
           "FmodChannelTap rejects zero channel count");
    expect(process(in.data(), out.data(), 64, -2) != 0,
           "FmodChannelTap rejects negative channel count");
    sprbedrock::audio::FmodChannelTap::detach(tapId);

    // 2. FmodSourceOcclusion rejects invalid channel counts and passes 1024 frames cleanly.
    void* chOcc = reinterpret_cast<void*>(0x7002);
    expect(sprbedrock::audio::FmodSourceOcclusion::attach(getSystem(), chOcc),
           "FmodSourceOcclusion attached");
    std::fill(out.begin(), out.end(), -77.0f);
    expect(process(in.data(), out.data(), kAndroidFrames, kChannels) == 0,
           "FmodSourceOcclusion processes 1024-frame unity block");
    expect(out.back() == in.back(),
           "FmodSourceOcclusion copies full 1024-frame block");
    expect(process(in.data(), out.data(), 64, 0) != 0,
           "FmodSourceOcclusion rejects zero channel count");
    expect(process(in.data(), out.data(), 64, -1) != 0,
           "FmodSourceOcclusion rejects negative channel count");
    sprbedrock::audio::FmodSourceOcclusion::stop();

    dlclose(lib);
}

} // namespace

int main() {
    testSafeRead();
    testArm64PrologueEntry();
    testArm64IntraWindowBranchGuard();
    testWorldHeightBounds();
    testFmodDspEdgeCases();
    std::printf("android14_safety_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
