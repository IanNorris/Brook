// Slot-local Clearwater shell selection on generic installs (generic_startup.h).
#include "generic_startup.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace brook;

static_assert(GenericPathEquals("/nix/boot/CWSHELL.ELF", GenericInstalledShellPath));
static_assert(!GenericPathEquals("/nix/boot/CWSHELL.EL", GenericInstalledShellPath));
static_assert(!GenericPathEquals(nullptr, GenericInstalledShellPath));
static_assert(GenericShellExecutablePath(GenericInstalledShellPath));
static_assert(GenericShellExecutablePath(GenericCapsuleShellPath));
static_assert(GenericShellExecutablePath(GenericCapsuleShellFatPath));

int main() {
    // Capsule shell present: only the exact installed path is redirected.
    assert(!strcmp(GenericShellExecPath(GenericInstalledShellPath, true), GenericCapsuleShellPath));
    const char* other[] = {"/nix/boot/CWSUP.ELF", "/nix/boot//CWSHELL.ELF", "/nix/boot/cwshell.elf",
                           "/nix/boot/CWSHELL.ELF.old", "/boot/CWSHELL.ELF", "CWSHELL.ELF", ""};
    for (const char* path : other)
        assert(GenericShellExecPath(path, true) == path);
    // No capsule shell (an older capsule, or the other slot): nothing changes.
    assert(GenericShellExecPath(GenericInstalledShellPath, false) == GenericInstalledShellPath);

    // The shell service accepts the installed and capsule spellings only.
    const char* refused[] = {"/nix/boot/CWSUP.ELF", "/boot/VKRENDER.ELF", "/boot/cwshell.elf",
                             "/nix/profile/bin/CWSHELL.ELF", "/tmp/CWSHELL.ELF", ""};
    for (const char* path : refused)
        assert(!GenericShellExecutablePath(path));
    assert(!GenericShellExecutablePath(nullptr));
    // The redirect target must itself be an accepted shell executable.
    assert(GenericShellExecutablePath(GenericShellExecPath(GenericInstalledShellPath, true)));
    std::puts("test_generic_shell_path: OK");
    return 0;
}
