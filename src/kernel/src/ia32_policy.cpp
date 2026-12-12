// ia32_policy.cpp -- IA-32 entry runtime flag (ia32_policy.h).
#include "ia32_policy.h"
#include "boot_features.h"
#include "kernel_constinit.h"
#include "serial.h"
#include "spinlock.h"
#include "vfs.h"
#include "update/feature_flags.h"

namespace brook {

// Kernels built with BROOK_IA32_ENTRY OFF cannot enable it.
__attribute__((weak)) bool Ia32EntryArm() { return false; }

namespace {
uint8_t g_mode = uint8_t(Ia32Mode::Auto);
bool g_enabled = false;
BROOK_CONSTINIT SpinLock g_lock{};

bool Marker(const char* path) {
    Vnode* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return false;
    VfsRelease(file);
    return true;
}
} // namespace

const char* Ia32ModeName(Ia32Mode mode) {
    return mode == Ia32Mode::Off ? "off" : mode == Ia32Mode::On ? "on" : "auto";
}

void Ia32EntryBootPolicy() {
    constexpr char flag[] = "ia32-entry";
    const auto settings = BootFeatureOverride(flag);
    const bool settingsOff = features::Matches(settings, "off");
    if (settings.data) BootFeatureApplied(flag);
    const Ia32Mode mode = Ia32ModeFor(Marker("/etc/ia32-entry-off"), Marker("/etc/ia32-entry-on"), settingsOff);
    __atomic_store_n(&g_mode, uint8_t(mode), __ATOMIC_RELEASE);
    SerialPrintf("ia32: entry %s (mode %s)\n", mode == Ia32Mode::On ? "enabling" : "disabled until 32-bit userland",
                 Ia32ModeName(mode));
    if (mode == Ia32Mode::On) Ia32EntryRequest("/etc/ia32-entry-on");
}

bool Ia32EntryRequest(const char* reason) {
    if (__atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE)) return true;
    SpinLockAcquire(&g_lock);
    bool enabled = g_enabled;
    if (!enabled && Ia32RequestEnables(true, Ia32Mode(__atomic_load_n(&g_mode, __ATOMIC_ACQUIRE)))) {
        enabled = Ia32EntryArm();
        if (enabled) __atomic_store_n(&g_enabled, true, __ATOMIC_RELEASE);
        SerialPrintf("ia32: entry %s for %s\n", enabled ? "enabled" : "unavailable (not compiled)", reason);
    }
    SpinLockRelease(&g_lock);
    return enabled;
}

bool Ia32EntryEnabled() { return __atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE); }

} // namespace brook
