#pragma once

#include <stdint.h>

// Brook kernel shell — boot script executor and interactive command line.
//
// The shell reads a simple line-based script format:
//   - Lines starting with '#' are comments
//   - Empty lines are ignored
//   - "run <path> [args...]" spawns a user-mode ELF process
//   - "wait" blocks until all running user processes exit
//   - "set <key> <value>" sets a shell variable (grid, scale, etc.)
//   - "clear" clears the TTY
//   - "ps" lists running processes
//   - "help" shows available commands
//
// Boot sequence:
//   1. ShellExecBootInit() runs the boot script
//   2. ShellInteractive() enters the interactive prompt
//
// Process placement:
//   The shell auto-tiles processes in a grid on the compositor.
//   "set grid <cols>x<rows>" overrides the default layout.
//   "set scale <n>" sets the compositor downscale factor.

namespace brook {

// Execute a boot script from a VFS path.
// Returns 0 on success, -1 if the file could not be opened or a command failed.
int ShellExecScript(const char* path);
int ShellExecBootInit();
// Only the kernel's verified guarded desktop handoff calls this entry point.
int ShellExecGuardedDesktop();
#if defined(BROOK_GENERIC_INSTALL)
// Only the normal generic startup worker calls this after the checked mount.
int ShellExecCheckedDesktop();
#endif

// Execute an inline script under the same serialized dispatch rules.
int ShellExecString(const char* script);

// Launch one command using the boot shell's environment/argument conventions.
// The line must begin with run; returns the spawned PID or a negative error.
int ShellLaunchCommand(const char* line);

struct Process;
struct FdEntry;
// Unpublished process for the debug job supervisor. Structured argv is never
// parsed as shell source. Merge environment overrides with desktop defaults.
Process* ShellCreateDebugJob(int argc, const char* const* argv, const char* cwd,
    int envc, const char* const* env, uint32_t uid, const FdEntry* standardFds,uint64_t jobTag,uint8_t requiredImage);

// Enter the interactive shell.  Reads from the keyboard, executes commands.
// Never returns (runs until shutdown/reboot).
[[noreturn]] void ShellInteractive();

// Default environment block passed to every user-mode process spawned by
// the shell.  Other in-kernel spawners (e.g. terminal.cpp launching bash)
// MUST extend this rather than build their own — otherwise SSL_CERT_FILE,
// WAYLAND_DISPLAY, XDG_*, GTK_*, FONTCONFIG_*, etc. silently disappear
// from descendant processes' environments.
//
// Returns a NULL-terminated array of "KEY=VALUE" strings.
const char* const* ShellGetDefaultEnvp();
// The Dell's Brook HasVK ICD passes its ownership checks; with the Intel render
// path on, ShellGetDefaultEnvp() then selects it through VK_DRIVER_FILES.
bool ShellDellVulkanAvailable();
// Set (for the rest of the boot) once `nv-xwayland-dri3` is on and the selected
// profile's marker is a trusted store file; read with an atomic load.
const bool* ShellXwaylandDri3Admission();
const char* ShellLaunchEnvironmentEntry(const char* entry, uint32_t uid);

// Number of entries (excluding the terminating nullptr) in
// ShellGetDefaultEnvp().
uint32_t ShellGetDefaultEnvpCount();

} // namespace brook
