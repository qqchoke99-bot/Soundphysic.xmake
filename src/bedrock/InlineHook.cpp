// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/InlineHook.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#if !defined(SPZR_HOST_TEST)
#include <dlfcn.h>
#endif

#if defined(__aarch64__)
#include "bedrock/Arm64Reloc.hpp"
#endif

#include "spzr/Log.hpp"

namespace sprbedrock::memory {

// Instruction-cache maintenance lives outside the anonymous namespace so both the
// runtime and the host test can call it by its C name.
extern "C" void spzrInlineHookFlushCode(void* begin, void* end) noexcept {
#if defined(__aarch64__)
    __builtin___clear_cache(static_cast<char*>(begin), static_cast<char*>(end));
#else
    (void)begin;
    (void)end;
#endif
}

namespace {

// Enough for the worst-case trampoline: four relocated instructions that each
// expand to five words (BL), plus the 16-byte absolute jump back.
constexpr size_t kMaxDisplaced = 32;
constexpr size_t kOriginalSnapshot = 64;

struct HookRecord {
    void* target{nullptr};
    void* detour{nullptr};
    void* trampoline{nullptr};
    size_t trampolineMapped{0};
    size_t displaced{0};
    bool viaPreloader{false};
    unsigned char original[kOriginalSnapshot]{};
};

std::mutex g_hookMutex;
HookRecord g_hooks[16]{};

HookRecord* findHook(void* target) noexcept {
    for (HookRecord& r : g_hooks)
        if (r.target == target) return &r;
    return nullptr;
}

#if !defined(SPZR_HOST_TEST)
// LeviLauncher's libpreloader.so exports pl::memory::hook / pl::memory::unhook
// (ABI-pure void*/int signature, backed by GlossHook with priority hook chaining).
// Delegating when available avoids overwriting another mod's detour stub and uses
// the launcher's device-tested ARM64/BTI relocation path.
using PreloaderHookFn = int (*)(void* target, void* detour, void** originalFunc, int priority);
using PreloaderUnhookFn = bool (*)(void* target, void* detour);

constexpr int kPreloaderPriorityNormal = 200;
constexpr const char* kPreloaderHookSym =
    "_ZN2pl6memory4hookEPvS1_PS1_NS0_12HookPriorityE";
constexpr const char* kPreloaderUnhookSym = "_ZN2pl6memory6unhookEPvS1_";
constexpr const char* kPreloaderLegacyHookSym = "pl_hook";
constexpr const char* kPreloaderLegacyUnhookSym = "pl_unhook";

struct PreloaderHookApi {
    PreloaderHookFn hook{nullptr};
    PreloaderUnhookFn unhook{nullptr};
    bool resolved{false};
};

void lookupPreloaderHookPair(void* scope, PreloaderHookApi& api) noexcept {
    if (scope == nullptr || api.resolved) return;
    auto h = reinterpret_cast<PreloaderHookFn>(dlsym(scope, kPreloaderHookSym));
    auto u = reinterpret_cast<PreloaderUnhookFn>(dlsym(scope, kPreloaderUnhookSym));
    if (h == nullptr || u == nullptr) {
        h = reinterpret_cast<PreloaderHookFn>(dlsym(scope, kPreloaderLegacyHookSym));
        u = reinterpret_cast<PreloaderUnhookFn>(dlsym(scope, kPreloaderLegacyUnhookSym));
    }
    if (h != nullptr && u != nullptr) {
        api.hook = h;
        api.unhook = u;
        api.resolved = true;
    }
}

PreloaderHookApi& preloaderHookApi() noexcept {
    static PreloaderHookApi api{};
    if (!api.resolved) {
        void* handle = dlopen("libpreloader.so", RTLD_NOW | RTLD_NOLOAD);
        if (handle != nullptr) {
            lookupPreloaderHookPair(handle, api);
            dlclose(handle);
        }
        if (!api.resolved) {
            lookupPreloaderHookPair(RTLD_DEFAULT, api);
        }
    }
    return api;
}
#endif

#if defined(__aarch64__)

// The stub occupies 16 bytes, i.e. exactly four AArch64 instructions.
constexpr size_t kWindow = 16;

// Publish the 64-bit target literal and trailing `br x16` BEFORE atomically
// storing the entry `ldr x16, #8` instruction so a concurrent thread entering
// the function can never execute `ldr x16, #8` against stale prologue bytes.
void writeJump(uint8_t* where, void* destination) noexcept {
    const uint32_t ldr = 0x58000050u;
    const uint32_t br = 0xD61F0200u;
    const uint64_t dest = reinterpret_cast<uint64_t>(destination);
    std::memcpy(where + 8, &dest, 8);
    __atomic_store_n(reinterpret_cast<uint32_t*>(where + 4), br, __ATOMIC_RELEASE);
    spzrInlineHookFlushCode(where + 4, where + 16);
    __atomic_store_n(reinterpret_cast<uint32_t*>(where), ldr, __ATOMIC_RELEASE);
}

void logWordRun(const char* what, const uint8_t* code, size_t count) noexcept {
    char text[128];
    int used = 0;
    for (size_t i = 0; i < count && used < static_cast<int>(sizeof(text)) - 12; ++i) {
        uint32_t insn = 0;
        std::memcpy(&insn, code + i * 4, 4);
        used += std::snprintf(text + used, sizeof(text) - static_cast<size_t>(used),
                              "%08x ", insn);
    }
    if (used > 0) text[used - 1] = '\0';
    SPZR_LOGW("hook: {} {}", what, text);
}

#else // host build (x86-64)

// Compact instruction-length decoder. Returns 0 for anything it does not fully
// understand, which makes hook() refuse instead of relocating garbage.
size_t modrmLength(const uint8_t* code, size_t limit) noexcept {
    if (limit < 1) return 0;
    const uint8_t modrm = code[0];
    const uint8_t mod = static_cast<uint8_t>(modrm >> 6);
    const uint8_t rm = static_cast<uint8_t>(modrm & 7);
    size_t length = 1;
    if (mod != 3 && rm == 4) { // SIB byte
        if (limit < length + 1) return 0;
        const uint8_t sib = code[length];
        length += 1;
        if (mod == 0 && (sib & 7) == 5) length += 4; // disp32 with no base
    }
    if (mod == 0 && rm == 5) length += 4; // RIP-relative disp32
    else if (mod == 1) length += 1;
    else if (mod == 2) length += 4;
    return length;
}

size_t decodeLength(const uint8_t* code, size_t limit) noexcept {
    size_t i = 0;
    bool operand16 = false;
    bool rexW = false;
    while (i < limit) { // legacy prefixes
        const uint8_t b = code[i];
        if (b == 0x66) { operand16 = true; ++i; continue; }
        if (b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x2E || b == 0x36 ||
            b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65)
        { ++i; continue; }
        break;
    }
    if (i < limit && code[i] >= 0x40 && code[i] <= 0x4F) {
        rexW = (code[i] & 0x08) != 0;
        ++i;
    }
    if (i >= limit) return 0;
    const uint8_t op = code[i++];
    const size_t immSize = operand16 ? 2 : 4;

    auto withModrm = [&](size_t extra, size_t immediate) -> size_t {
        if (i >= limit) return 0;
        const size_t modrm = modrmLength(code + i, limit - i);
        if (modrm == 0) return 0;
        const size_t total = i + modrm + extra + immediate;
        return total <= limit ? total : 0;
    };

    if (op == 0x90) return i;                       // nop
    if (op >= 0x50 && op <= 0x57) return i;         // push r64
    if (op >= 0x58 && op <= 0x5F) return i;         // pop r64
    if (op >= 0xB0 && op <= 0xB7) return i + 1;     // mov r8, imm8
    if (op >= 0xB8 && op <= 0xBF) return i + (rexW ? 8 : immSize); // mov r, imm
    if (op == 0x68) return i + 4;
    if (op == 0x6A) return i + 1;
    if (op == 0xC3 || op == 0xC2 || op == 0xCC || op == 0xC9) return 0; // ret/padding: refuse
    if (op == 0xE8 || op == 0xE9 || op == 0xEB) return 0;              // rel call/jmp: refuse
    if (op >= 0x70 && op <= 0x7F) return 0;                            // jcc rel8: refuse
    if (op == 0x0F) {
        if (i >= limit) return 0;
        const uint8_t op2 = code[i++];
        if (op2 >= 0x80 && op2 <= 0x8F) return 0;      // jcc rel32: refuse
        if (op2 == 0x05 || op2 == 0x0B) return i;      // syscall / ud2
        if (op2 == 0x1F) return withModrm(0, 0);       // multi-byte nop
        if ((op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2F) ||
            (op2 >= 0x40 && op2 <= 0x4F) || (op2 >= 0x90 && op2 <= 0x9F) ||
            op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
            op2 == 0xAF || op2 == 0xC1)
            return withModrm(0, 0);
        return 0;
    }
    // ALU group with ModRM: add/or/adc/sbb/and/sub/xor/cmp (00-3B) and mov/lea (88-8B)
    if ((op <= 0x3B && (op & 7) <= 5) || op == 0x63 || op == 0x84 || op == 0x85 ||
        op == 0x86 || op == 0x87 || op == 0x88 || op == 0x89 || op == 0x8A || op == 0x8B ||
        op == 0x8D || op == 0x8F)
        return withModrm(0, 0);
    if (op == 0x80 || op == 0x82) return withModrm(0, 1);
    if (op == 0x81) return withModrm(0, immSize);
    if (op == 0x83) return withModrm(0, 1);
    if (op == 0xC6) return withModrm(0, 1);
    if (op == 0xC7) return withModrm(0, immSize);
    if (op == 0x69) return withModrm(0, immSize);
    if (op == 0x6B) return withModrm(0, 1);
    if (op == 0xF6) return withModrm(0, 1);
    if (op == 0xF7) return withModrm(0, immSize);
    if (op == 0xFE || op == 0xFF) return withModrm(0, 0);
    if (op == 0xD0 || op == 0xD1 || op == 0xD2 || op == 0xD3) return withModrm(0, 0);
    return 0;
}

// The x86 patch is a 12-byte absolute jump; the window is rounded up to whole
// instructions so the patch never cuts one in half.
constexpr size_t kWindow = 16;

size_t displacedLength(const uint8_t* code) noexcept {
    size_t total = 0;
    while (total < kWindow) {
        const size_t length = decodeLength(code + total, 32);
        if (length == 0) return 0;
        total += length;
    }
    return total;
}

void writeJump(uint8_t* where, void* destination) noexcept {
    // movabs rax, imm64 ; jmp rax  (12 bytes)
    const uint8_t movabs[] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t jmpRax[] = {0xFF, 0xE0};
    const uint64_t dest = reinterpret_cast<uint64_t>(destination);
    std::memcpy(where, movabs, sizeof(movabs));
    std::memcpy(where + 2, &dest, 8);
    std::memcpy(where + 10, jmpRax, sizeof(jmpRax));
}

// Trampoline -> original body. A rel32 jmp is not usable here: mmap() places the
// trampoline far outside +-2GB of the executable text, so `jmp rel32` silently
// became a wild jump. `jmp qword ptr [rip+0]` is absolute and clobbers no register.
constexpr size_t kReturnJumpSize = 14;

void writeReturnJump(uint8_t* where, void* destination) noexcept {
    const uint8_t jmpIndirect[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    const uint64_t dest = reinterpret_cast<uint64_t>(destination);
    std::memcpy(where, jmpIndirect, sizeof(jmpIndirect));
    std::memcpy(where + sizeof(jmpIndirect), &dest, 8);
}

#endif

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// Maps one page for the trampoline, preferring an address within +-128 MB of the
// target. A reachable trampoline lets the return path be a plain `b`, which matters
// for two reasons: an unconditional direct branch is not subject to BTI landing-pad
// checks when the hooked library is built with them, and it is 4 bytes instead of 16.
// On Android the anonymous mmap region is terabytes away from the library, so this
// hint is what actually makes the direct branch possible.
void* mapTrampoline(void* target, size_t size) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(target);
    // Scan in 4 MiB steps inside (-124 MiB, +124 MiB) so the return branch from
    // the trampoline stays strictly inside the AArch64 +-128 MiB direct `B`
    // range even around large shared libraries.
    constexpr std::uintptr_t kStep = 0x00400000; // 4 MiB
    for (int step = 1; step <= 31; ++step) {
        const auto delta = static_cast<std::uintptr_t>(step) * kStep;
        for (int direction : {1, -1}) {
            if (direction < 0 && base <= delta + 0x10000u) continue;
            const std::uintptr_t candidate = (direction > 0) ? base + delta : base - delta;
            const auto aligned = candidate & ~static_cast<std::uintptr_t>(size - 1);
            void* mapped = mmap(reinterpret_cast<void*>(aligned), size,
                                PROT_READ | PROT_WRITE | PROT_EXEC,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (mapped == reinterpret_cast<void*>(aligned)) return mapped;
            if (mapped != MAP_FAILED) munmap(mapped, size);
        }
    }
    return mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

} // namespace

int hook(void* target, void* detour, void** originalTarget) noexcept {
    return hookWithExistingStub(target, detour, originalTarget, 0);
}

int hookWithExistingStub(void* target, void* detour, void** originalTarget,
                         std::size_t existingStubBytes) noexcept {
    if (target == nullptr || detour == nullptr || originalTarget == nullptr) return -1;
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (findHook(target) != nullptr) {
        SPZR_LOGW("hook: target {} already hooked", target);
        return -2;
    }

    HookRecord* slot = findHook(nullptr);
    if (slot == nullptr) {
        SPZR_LOGW("hook: hook table full");
        return -6;
    }

#if !defined(SPZR_HOST_TEST)
    // Prefer LeviLauncher's chained preloader hook API when present in-process.
    // Note: originalTarget must point to static-lifetime storage because the
    // preloader may re-point it when another mod enters or leaves the chain.
    PreloaderHookApi& plApi = preloaderHookApi();
    if (plApi.resolved) {
        const int rc = plApi.hook(target, detour, originalTarget, kPreloaderPriorityNormal);
        if (rc == 0 && *originalTarget != nullptr) {
            slot->target = target;
            slot->detour = detour;
            slot->trampoline = *originalTarget;
            slot->viaPreloader = true;
            SPZR_LOGI("hook installed (preloader): target={} detour={} trampoline={} "
                      "existingStub={}B",
                      target, detour, *originalTarget, existingStubBytes);
            return 0;
        }
        SPZR_LOGW("hook: preloader hook returned {} for {} (existingStub={}B), "
                  "trying inline fallback",
                  rc, target, existingStubBytes);
    }
#endif

    // Never stomp a non-16B foreign hook stub with a raw fallback overwrite.
    if (existingStubBytes != 0 && existingStubBytes != kStubSize) {
        SPZR_LOGW("hook: refusing fallback over {}B existing stub at {} (needs preloader)",
                  existingStubBytes, target);
        return -8;
    }

    uint8_t* prologue = static_cast<uint8_t*>(target);
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return -4;
    const size_t mapped = static_cast<size_t>(pageSize);

    void* tramp = mapTrampoline(target, mapped);
    if (tramp == MAP_FAILED) {
        SPZR_LOGW("hook: trampoline mmap failed");
        return -5;
    }
    auto* trampCode = static_cast<uint8_t*>(tramp);

    // The trampoline body is assembled word by word: relocated instructions first,
    // then the return path back into the original function.
    std::vector<uint32_t> body;
    body.reserve(32);
    size_t displaced = 0;
    size_t relocatedCount = 0;
    bool directReturn = false;
#if defined(__aarch64__)
    uint32_t singleWordChainB = 0;
#endif

#if defined(__aarch64__)
    const auto reloc = arm64::relocateWindow(prologue,
                                             reinterpret_cast<uint64_t>(prologue),
                                             kWindow, body);
    if (!reloc.ok) {
        SPZR_LOGW("hook: prologue at {} refused ({})", target, reloc.reason);
        logWordRun("hook: prologue words:", prologue, 4);
        munmap(tramp, mapped);
        return -3;
    }
    if (existingStubBytes != 0 && !reloc.selfContainedJump) {
        SPZR_LOGW("hook: existing 16B stub at {} is not a self-contained jump; refusing fallback",
                  target);
        logWordRun("hook: prologue words:", prologue, 4);
        munmap(tramp, mapped);
        return -8;
    }
    displaced = reloc.displacedBytes;
    relocatedCount = reloc.relocatedPcRelative;

    if (reloc.selfContainedJump) {
        // `body` already jumps unconditionally to the prior hook's detour. Append
        // an 8-byte-aligned dispatch stub in `tramp` and patch ONLY word 0 of
        // `prologue` with a single architecturally atomic `B dispatch` (ARM DDI
        // 0487 B2.2.5), leaving `prologue + 4..15` completely untouched for any
        // concurrent thread and avoiding unaligned 64-bit literal writes.
        if ((body.size() % 2) != 0) body.push_back(arm64::kNop);
        const auto dispatchAddr = reinterpret_cast<std::uintptr_t>(tramp) + body.size() * 4;
        const auto entryPc = reinterpret_cast<std::uintptr_t>(prologue);
        const auto fwdDist = static_cast<std::int64_t>(dispatchAddr) -
                             static_cast<std::int64_t>(entryPc);
        if (fwdDist < -(1LL << 27) || fwdDist >= (1LL << 27)) {
            SPZR_LOGW("hook: trampoline island out of +-128MB range for existing hook at {}",
                      target);
            munmap(tramp, mapped);
            return -8;
        }
        const auto detourAddr = reinterpret_cast<std::uint64_t>(detour);
        body.push_back(arm64::kLdrX17Literal);
        body.push_back(arm64::kBrX17);
        body.push_back(static_cast<uint32_t>(detourAddr & 0xFFFFFFFFu));
        body.push_back(static_cast<uint32_t>(detourAddr >> 32));
        singleWordChainB = arm64::encodeB(static_cast<std::int32_t>(fwdDist));
        displaced = 4; // only word 0 is patched and restored on unhook
        directReturn = true;
    } else {
        // Return into the original function. A direct branch is preferred: it stays
        // inside +-128 MB, costs one word, and sidesteps BTI landing-pad checks.
        const auto continuation = reinterpret_cast<std::uintptr_t>(prologue + displaced);
        const auto branchPc = reinterpret_cast<std::uintptr_t>(tramp) + body.size() * 4;
        const auto distance = static_cast<std::int64_t>(continuation) -
                              static_cast<std::int64_t>(branchPc);
        if (distance >= -(1LL << 27) && distance < (1LL << 27)) {
            body.push_back(arm64::encodeB(static_cast<std::int32_t>(distance)));
            directReturn = true;
        } else {
            if ((body.size() % 2) != 0) body.push_back(arm64::kNop);
            body.push_back(arm64::kLdrX17Literal);
            body.push_back(arm64::kBrX17);
            body.push_back(static_cast<uint32_t>(continuation & 0xFFFFFFFFu));
            body.push_back(static_cast<uint32_t>(continuation >> 32));
        }
    }
#else
    displaced = displacedLength(prologue);
    if (displaced == 0) {
        SPZR_LOGW("hook: prologue at {} is not safely relocatable", target);
        munmap(tramp, mapped);
        return -3;
    }
    std::vector<uint8_t> hostBody(displaced + kReturnJumpSize);
    std::memcpy(hostBody.data(), prologue, displaced);
    writeReturnJump(hostBody.data() + displaced, prologue + displaced);
    std::memcpy(trampCode, hostBody.data(), hostBody.size());
#endif

    if (displaced > kOriginalSnapshot) {
        SPZR_LOGW("hook: displaced window too large ({})", displaced);
        munmap(tramp, mapped);
        return -3;
    }

#if defined(__aarch64__)
    const size_t trampolineSize = body.size() * 4;
#else
    const size_t trampolineSize = displaced + kReturnJumpSize;
#endif
    if (trampolineSize > mapped) {
        SPZR_LOGW("hook: trampoline does not fit in one page ({})", trampolineSize);
        munmap(tramp, mapped);
        return -5;
    }
#if defined(__aarch64__)
    std::memcpy(trampCode, body.data(), trampolineSize);
#endif

    if (mprotect(tramp, mapped, PROT_READ | PROT_EXEC) != 0)
        SPZR_LOGW("hook: trampoline mprotect failed, leaving page RWX");
    spzrInlineHookFlushCode(trampCode, trampCode + trampolineSize);

    // Patch the entry point last, and only once the trampoline is executable AND
    // *originalTarget is already published with release semantics so a thread
    // entering the detour on the very next cycle never observes a null original.
    const long pageStart = reinterpret_cast<long>(prologue) & ~(pageSize - 1);
    uint8_t* pagePtr = reinterpret_cast<uint8_t*>(pageStart);
    const size_t patchEnd = static_cast<size_t>(reinterpret_cast<long>(prologue) +
                                                static_cast<long>(displaced) - pageStart);
    const size_t patchPages =
        ((patchEnd + static_cast<size_t>(pageSize) - 1) / static_cast<size_t>(pageSize)) *
        static_cast<size_t>(pageSize);
    if (mprotect(pagePtr, patchPages, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        SPZR_LOGW("hook: code page mprotect failed");
        munmap(tramp, mapped);
        return -7;
    }

    // Keep the original bytes: the trampoline now holds relocated code, not a copy
    // of the prologue, so unhook() must restore from this snapshot.
    std::memcpy(slot->original, prologue, displaced);
    slot->target = target;
    slot->detour = detour;
    slot->trampoline = tramp;
    slot->trampolineMapped = mapped;
    slot->displaced = displaced;
    slot->viaPreloader = false;
    __atomic_store_n(originalTarget, tramp, __ATOMIC_RELEASE);

#if defined(__aarch64__)
    if (singleWordChainB != 0) {
        __atomic_store_n(reinterpret_cast<uint32_t*>(prologue),
                         singleWordChainB, __ATOMIC_RELEASE);
    } else {
        writeJump(prologue, detour);
    }
#else
    writeJump(prologue, detour);
    // Pad the remainder of the patched window with NOPs.
    std::memset(prologue + 12, 0x90, displaced - 12);
#endif
    spzrInlineHookFlushCode(prologue, prologue + displaced);
    if (mprotect(pagePtr, patchPages, PROT_READ | PROT_EXEC) != 0)
        SPZR_LOGW("hook: restoring RX on code page failed");

    SPZR_LOGI("hook installed: target={} detour={} trampoline={} displaced={} relocated={} "
              "directReturn={}",
              target, detour, tramp, displaced, relocatedCount, directReturn);
    return 0;
}

bool unhook(void* target, void* detour) noexcept {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    HookRecord* slot = findHook(target);
    if (slot == nullptr || (detour != nullptr && slot->detour != detour)) return false;

#if !defined(SPZR_HOST_TEST)
    if (slot->viaPreloader) {
        PreloaderHookApi& plApi = preloaderHookApi();
        const bool ok = plApi.resolved && plApi.unhook(slot->target, slot->detour);
        *slot = HookRecord{};
        return ok;
    }
#endif

    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return false;
    uint8_t* prologue = static_cast<uint8_t*>(target);
    const long pageStart = reinterpret_cast<long>(prologue) & ~(pageSize - 1);
    const size_t patchEnd = static_cast<size_t>(reinterpret_cast<long>(prologue) +
                                                static_cast<long>(slot->displaced) - pageStart);
    const size_t patchPages =
        ((patchEnd + static_cast<size_t>(pageSize) - 1) / static_cast<size_t>(pageSize)) *
        static_cast<size_t>(pageSize);
    if (mprotect(reinterpret_cast<uint8_t*>(pageStart), patchPages,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return false;

#if defined(__aarch64__)
    // Restore the trailing 12 bytes first, then atomically restore the entry word.
    if (slot->displaced > 4) {
        std::memcpy(prologue + 4, slot->original + 4, slot->displaced - 4);
        spzrInlineHookFlushCode(prologue + 4, prologue + slot->displaced);
    }
    uint32_t firstWord = 0;
    std::memcpy(&firstWord, slot->original, 4);
    __atomic_store_n(reinterpret_cast<uint32_t*>(prologue), firstWord, __ATOMIC_RELEASE);
#else
    std::memcpy(prologue, slot->original, slot->displaced);
#endif
    spzrInlineHookFlushCode(prologue, prologue + slot->displaced);
    if (mprotect(reinterpret_cast<uint8_t*>(pageStart), patchPages,
                 PROT_READ | PROT_EXEC) != 0)
        SPZR_LOGW("unhook: restoring RX failed");

    munmap(slot->trampoline, slot->trampolineMapped);
    *slot = HookRecord{};
    return true;
}

} // namespace sprbedrock::memory
