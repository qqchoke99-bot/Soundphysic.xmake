// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace sprbedrock::memory {

// Minimal AArch64 inline-hook engine.
//
// Layout of the patched entry point (16 bytes, the smallest stub that can reach
// any address in a 64-bit space):
//
//   0: 58000050   ldr x16, #8      ; x16 = literal at +8
//   4: d61f0200   br  x16
//   8: <absolute 64-bit target>
//
// The displaced prologue is relocated into a trampoline page which ends with the
// same 16-byte absolute jump back to `target + kStubSize`. Prologues containing
// PC-relative instructions (B/BL/ADR/ADRP/LDR-literal/CBZ/TBZ) are rejected
// instead of being relocated incorrectly.
//
// The host build uses an x86-64 `movabs rax, imm64 ; jmp rax` stub with the same
// 16-byte footprint, so the test suite exercises the real hook/unhook logic.

constexpr size_t kStubSize = 16;

struct HookInfo {
    void* target{nullptr};
    void* detour{nullptr};
};

// Installs a detour on `target` and stores a trampoline entry point (which runs
// the relocated prologue, then continues into the original function) in
// `originalTarget`. When `existingStubBytes` is non-zero, `target` is already
// patched by another mod/launcher hook and will be chained safely via
// `pl::memory::hook` (or an atomic single-word island branch over a verified
// 16-byte stub). Returns 0 on success, negative on refusal.
int hook(void* target, void* detour, void** originalTarget) noexcept;
int hookWithExistingStub(void* target, void* detour, void** originalTarget,
                         std::size_t existingStubBytes) noexcept;
bool unhook(void* target, void* detour) noexcept;

} // namespace sprbedrock::memory
