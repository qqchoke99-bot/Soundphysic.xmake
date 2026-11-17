// Detour engine tests: install, dispatch, trampoline, argument forwarding, return
// value, double-install rejection, re-entrancy, unhook restoration, reuse.

#include "bedrock/InlineHook.hpp"

#include <cstdio>

extern "C" void sprzInlineHookFlushCode(void* begin, void* end) noexcept;

namespace {

using Binary = int (*)(int, int);
using Plain = int (*)();

volatile int g_calls = 0;
volatile int g_hookedValue = 0;
void* g_original = nullptr;

#define SPRZ_NOINLINE __attribute__((noinline))

// The prologue must be position independent and long enough for the 16-byte stub.
SPRZ_NOINLINE int addImpl(int a, int b) {
    volatile int sink = a;
    sink = sink + 7;
    sink = sink - 7;
    return sink + b;
}

SPRZ_NOINLINE int hookedAdd(int a, int b) {
    g_calls = g_calls + 1;
    g_hookedValue = a * 100 + b;
    auto original = reinterpret_cast<Binary>(g_original);
    return original != nullptr ? original(a, b) : -1;
}

SPRZ_NOINLINE int plainImpl() {
    volatile int x = 5;
    x = x * 2;
    x = x + 1;
    return x;
}

SPRZ_NOINLINE int hookedPlain() {
    g_calls = g_calls + 1;
    return 99;
}

void flush(void* target) {
    sprzInlineHookFlushCode(target, static_cast<char*>(target) + 16);
}

bool check(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "detour_test FAILED: %s\n", what);
    return condition;
}

} // namespace

int main() {
    bool ok = true;
    Binary target = &addImpl;

    // 1. baseline behavior before any patching
    ok &= check(target(2, 3) == 5, "baseline addImpl(2,3) == 5");

    // 2. install
    void* original = nullptr;
    const int rc = sprbedrock::memory::hook(reinterpret_cast<void*>(target),
                                            reinterpret_cast<void*>(&hookedAdd), &original);
    ok &= check(rc == 0 && original != nullptr, "hook install returned a trampoline");
    g_original = original;
    flush(reinterpret_cast<void*>(target));

    // 3 + 4. dispatch through the detour, with the original arguments and result
    const int hooked = target(4, 6);
    ok &= check(g_calls == 1, "detour was entered exactly once");
    ok &= check(g_hookedValue == 406, "detour received the original arguments");
    ok &= check(hooked == 10, "detour result matches the original computation");

    // 5. the trampoline runs the displaced prologue and returns to the target body
    auto trampoline = reinterpret_cast<Binary>(original);
    ok &= check(trampoline(3, 4) == 7, "trampoline reproduces the original result");

    // 6. double install is refused instead of corrupting the prologue
    void* second = nullptr;
    const int dup = sprbedrock::memory::hook(reinterpret_cast<void*>(target),
                                             reinterpret_cast<void*>(&hookedAdd), &second);
    ok &= check(dup == -2 && second == nullptr, "second hook on the same target is refused");

    // 7. re-entrancy: the detour calling the trampoline must not loop back
    const int before = g_calls;
    (void)target(1, 1);
    ok &= check(g_calls == before + 1, "trampoline call does not re-enter the detour");

    // 8. unhook with a mismatched detour is refused, with the right one succeeds
    ok &= check(sprbedrock::memory::unhook(reinterpret_cast<void*>(target),
                                           reinterpret_cast<void*>(&hookedPlain)) == false,
                "unhook with a mismatched detour is refused");
    ok &= check(sprbedrock::memory::unhook(reinterpret_cast<void*>(target),
                                           reinterpret_cast<void*>(&hookedAdd)),
                "unhook succeeded");

    // 9. post-unhook behavior is the original again, and the hook table is reusable
    const int callsAfterUnhook = g_calls;
    ok &= check(target(5, 6) == 11, "target computes normally after unhook");
    ok &= check(g_calls == callsAfterUnhook, "detour is no longer called after unhook");

    Plain plain = &plainImpl;
    void* plainOriginal = nullptr;
    ok &= check(sprbedrock::memory::hook(reinterpret_cast<void*>(plain),
                                         reinterpret_cast<void*>(&hookedPlain),
                                         &plainOriginal) == 0,
                "second target hooked independently");
    flush(reinterpret_cast<void*>(plain));
    ok &= check(plain() == 99, "second detour dispatches");
    ok &= check(reinterpret_cast<Plain>(plainOriginal)() == 11,
                "second trampoline reproduces the original");
    ok &= check(sprbedrock::memory::unhook(reinterpret_cast<void*>(plain),
                                           reinterpret_cast<void*>(&hookedPlain)),
                "second target unhooked");
    ok &= check(plain() == 11, "second target restored");

    if (ok) std::puts("detour_test: 9/9 ok");
    return ok ? 0 : 1;
}
