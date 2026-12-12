// Profile path table (boot_paths.h): flavour -> SHELL, bash, wallpaper and
// shortcut paths. Pins the 12 Dec values each machine was verified with.
#include "boot_paths.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace brook;

static bool Eq(const char* a, const char* b) { return a && b && !std::strcmp(a, b); }

int main() {
    const auto& stick = BootPathsFor(BootFlavour::Stick);
    assert(Eq(stick.shellEnv, "SHELL=/boot/BIN/BASH"));
    assert(stick.bashCount == 4 && Eq(stick.bash[0], "/boot/BIN/BASH") && Eq(stick.bash[3], "/bin/bash"));
    assert(stick.wallpaperCount == 1 && Eq(stick.wallpaper[0], "/boot/WALLPAPER.RAW"));
    assert(Eq(stick.shortcutsRoot, "/boot/SHORTCUTS") && !stick.shortcutsAfterDesktopReady);

    const auto& generic = BootPathsFor(BootFlavour::GenericInstall);
    assert(Eq(generic.shellEnv, "SHELL=/nix/profile/bin/bash"));
    assert(generic.bashCount == 1 && Eq(generic.bash[0], "/nix/profile/bin/bash"));
    assert(generic.wallpaperCount == 2 && Eq(generic.wallpaper[0], "/nix/boot/WALLPAPER.RAW") &&
           Eq(generic.wallpaper[1], "/boot/WALLPAPER.RAW"));
    assert(Eq(generic.shortcutsRoot, "/nix/boot/SHORTCUTS") && generic.shortcutsAfterDesktopReady);

    for (const BootPaths* p : {&stick, &generic}) {
        // SHELL is the first bash candidate; the prefix and Terminal
        // shortcut sit under the root.
        assert(Eq(p->shellEnv + 6, p->bash[0]));
        const size_t root = std::strlen(p->shortcutsRoot);
        assert(!std::strncmp(p->shortcutsPrefix, p->shortcutsRoot, root) && Eq(p->shortcutsPrefix + root, "/"));
        assert(!std::strncmp(p->terminalShortcut, p->shortcutsPrefix, root + 1) &&
               Eq(p->terminalShortcut + root + 1, "TERMINAL.RC"));
        assert(p->bashCount <= 4 && p->wallpaperCount <= 2);
        for (uint32_t i = 0; i < p->bashCount; ++i) assert(p->bash[i]);
        for (uint32_t i = 0; i < p->wallpaperCount; ++i) assert(p->wallpaper[i]);
    }
#if defined(BROOK_GENERIC_INSTALL)
    assert(&ImageBootPaths == &generic);
#else
    assert(&ImageBootPaths == &stick);
#endif
    std::puts("test_boot_paths: ok");
}
