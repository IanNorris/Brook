#pragma once
// boot_paths.h -- per-flavour desktop paths in one table, chosen by the image
// flavour rather than by which files happen to exist.
//
//   stick (RTX boot stick, QEMU): bash, wallpaper and shortcuts on the boot
//     volume (/boot, the initrd and stick ESP);
//   generic install (Dell): bash from the checked Nix profile, the
//     full-resolution wallpaper and the shortcuts in the checked store
//     (/nix/boot), the shortcuts only once the generic desktop is ready.
//
// The flavour is still the compile-time image profile (BROOK_GENERIC_INSTALL)
// until the runtime-flavour step (plan step 9) reads it from the handoff.
// Host-tested in src/tests/test_boot_paths.
#include <stdint.h>

namespace brook {

enum class BootFlavour : uint8_t { Stick, GenericInstall };

struct BootPaths {
    const char* shellEnv;            // the SHELL= entry of the default environment
    const char* bash[4];             // Terminal bash, first existing wins
    uint32_t bashCount;
    const char* wallpaper[2];        // first readable wins
    uint32_t wallpaperCount;
    const char* shortcutsRoot;       // desktop shortcuts directory
    const char* shortcutsPrefix;     // root + "/"
    const char* terminalShortcut;    // the built-in Terminal shortcut
    bool shortcutsAfterDesktopReady; // generic: wait for GenericDesktopReady()
};

inline constexpr BootPaths StickBootPaths{
    "SHELL=/boot/BIN/BASH",
    {"/boot/BIN/BASH", "/boot/BIN/bash", "/boot/bin/bash", "/bin/bash"}, 4,
    {"/boot/WALLPAPER.RAW", nullptr}, 1,
    "/boot/SHORTCUTS", "/boot/SHORTCUTS/", "/boot/SHORTCUTS/TERMINAL.RC",
    false,
};
inline constexpr BootPaths GenericInstallBootPaths{
    "SHELL=/nix/profile/bin/bash",
    {"/nix/profile/bin/bash", nullptr, nullptr, nullptr}, 1,
    // The 8 MiB capsule initrd only has room for a reduced wallpaper copy.
    {"/nix/boot/WALLPAPER.RAW", "/boot/WALLPAPER.RAW"}, 2,
    "/nix/boot/SHORTCUTS", "/nix/boot/SHORTCUTS/", "/nix/boot/SHORTCUTS/TERMINAL.RC",
    true,
};

constexpr const BootPaths& BootPathsFor(BootFlavour flavour) {
    return flavour == BootFlavour::GenericInstall ? GenericInstallBootPaths : StickBootPaths;
}

#if defined(BROOK_GENERIC_INSTALL)
inline constexpr BootFlavour ImageBootFlavour = BootFlavour::GenericInstall;
#else
inline constexpr BootFlavour ImageBootFlavour = BootFlavour::Stick;
#endif
inline constexpr const BootPaths& ImageBootPaths = BootPathsFor(ImageBootFlavour);

} // namespace brook
