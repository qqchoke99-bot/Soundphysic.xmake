// Link-time-only stub for the launcher's preloader.
//
// The mod no longer references pl::modmenu symbols directly (they are dlsym'd at
// runtime), but the launcher's loader still expects its native mods to carry a
// DT_NEEDED entry for libpreloader.so so the module is bound against the
// preloader that is already in the process. This target produces a tiny shared
// object with that soname; the stub itself is never shipped inside the levipack.

extern "C" int sprzPreloaderLinkStub() noexcept { return 0; }
