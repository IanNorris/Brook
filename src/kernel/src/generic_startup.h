#pragma once

#include "boot_protocol/boot_install_policy.h"
#include <stddef.h>

namespace brook {

inline constexpr char GenericEarlyNetworkPath[] = "/etc/early-network";
inline constexpr char GenericInstalledXhciPath[] = "/nix/boot/drivers/XHCI.MOD";
inline constexpr char GenericDiagnosticXhciPath[] = "/drivers/XHCIDIAG.MOD";
inline constexpr char GenericInstalledBootDir[] = "/nix/boot";
inline constexpr char GenericInstalledInitPath[] = "/nix/boot/INIT.RC";
inline constexpr char GenericInstalledShellPath[] = "/nix/boot/CWSHELL.ELF";
inline constexpr char GenericInstalledSupervisorPath[] = "/nix/boot/VKSUP.ELF";
inline constexpr char GenericInstalledBashPath[] = "/nix/profile/bin/bash";
inline constexpr char GenericInstalledMachineId[] = "/nix/etc/machine-id";
inline constexpr char GenericRuntimeMachineId[] = "/etc/machine-id";
inline constexpr size_t GenericMachineIdBytes = 33;
// Glass on the generic Dell: the signed capsule carries the Vulkan desktop
// supervisor and renderer, the kernel authorizes only /boot/VKRENDER.ELF, and
// the startup worker starts them after the installed INIT.RC (which is shared
// with kernels that lack the renderer syscalls). A file at the persistent
// opt-out path keeps the software desktop.
inline constexpr char GenericGlassSupervisorPath[] = "/boot/VKSUP.ELF";
inline constexpr char GenericGlassRendererPath[] = "/boot/VKRENDER.ELF";
inline constexpr char GenericGlassOptOutPath[] = "/nix/var/brook/no-glass";
// The renderer needs the Brook HasVK ICD (/nix/system/graphics/...-brook1,
// seeded by the hardware store builder; the kernel then sets VK_DRIVER_FILES).
// Without it the Vulkan loader finds only the profile's stock Mesa: ANV has no
// Broadwell, and stock HasVK refuses to start while I915_PARAM_HAS_EXEC_CAPTURE
// is 0, so the renderer would retry device creation forever. This opt-in marker
// starts Glass anyway and reports HAS_EXEC_CAPTURE=1 to the boot renderer only
// (the kernel already accepts EXEC_OBJECT_CAPTURE as a bounded hint).
inline constexpr char GenericGlassStockHasvkPath[] = "/nix/var/brook/glass-stock-hasvk";
inline constexpr char GenericGlassStartLine[] =
    "run --service --once --console --uid 1000 /boot/VKSUP.ELF --async-partial /boot/VKRENDER.ELF";

enum class GenericGlassStart : uint8_t { Start, StartStockHasvk, OptedOut, IntelRenderOff, CapsuleIncomplete, NoVulkanIcd };

inline constexpr GenericGlassStart GenericChooseGlass(bool optedOut, bool intelRender, bool supervisor,
                                                      bool renderer, bool brookIcd, bool stockHasvk) {
    if (optedOut) return GenericGlassStart::OptedOut;
    if (!intelRender) return GenericGlassStart::IntelRenderOff;
    if (!supervisor || !renderer) return GenericGlassStart::CapsuleIncomplete;
    if (brookIcd) return GenericGlassStart::Start;
    return stockHasvk ? GenericGlassStart::StartStockHasvk : GenericGlassStart::NoVulkanIcd;
}
inline constexpr bool GenericGlassStarts(GenericGlassStart decision) {
    return decision == GenericGlassStart::Start || decision == GenericGlassStart::StartStockHasvk;
}

inline constexpr const char* GenericGlassStartName(GenericGlassStart decision) {
    switch (decision) {
    case GenericGlassStart::Start: return "starting the capsule renderer";
    case GenericGlassStart::StartStockHasvk:
        return "starting the capsule renderer on stock HasVK (/nix/var/brook/glass-stock-hasvk; exec capture reported)";
    case GenericGlassStart::NoVulkanIcd:
        return "skipped: no Brook HasVK ICD at /nix/system/graphics/intel-vulkan-26.0.6-brook1 "
               "(stage it, or opt in with /nix/var/brook/glass-stock-hasvk)";
    case GenericGlassStart::OptedOut: return "skipped: /nix/var/brook/no-glass present";
    case GenericGlassStart::IntelRenderOff: return "skipped: Intel render path not enabled this boot";
    case GenericGlassStart::CapsuleIncomplete: return "skipped: capsule lacks /boot/VKSUP.ELF or /boot/VKRENDER.ELF";
    }
    return "?";
}

#if defined(BROOK_GENERIC_DELL_GLASS)
// True once the startup worker chose StartStockHasvk: the i915 shim then
// reports HAS_EXEC_CAPTURE to the authorized boot renderer.
bool GenericGlassExecCaptureHint();
#endif

inline constexpr bool GenericMachineIdValid(const char* bytes, size_t count) {
    if (!bytes || count != GenericMachineIdBytes || bytes[count - 1] != '\n') return false;
    bool nonzero = false;
    for (size_t i = 0; i + 1 < count; ++i) {
        const char c = bytes[i];
        if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) return false;
        nonzero |= c != '0';
    }
    return nonzero;
}

enum class GenericNetworkMarker : uint8_t { Absent, EarlyNetwork, Invalid };
enum class GenericXhciPhase : uint8_t { Deferred, RecoveryBootstrap, EarlyNetwork, Disabled };

inline constexpr GenericNetworkMarker GenericParseEarlyNetwork(const char* bytes, size_t count) {
    return bytes && count == 2 && bytes[0] == '1' && bytes[1] == '\n'
        ? GenericNetworkMarker::EarlyNetwork : GenericNetworkMarker::Invalid;
}

inline constexpr GenericXhciPhase GenericChooseXhci(bool recovery, GenericNetworkMarker marker,
                                                   bool usableOperators) {
    if (marker == GenericNetworkMarker::EarlyNetwork && usableOperators)
        return GenericXhciPhase::EarlyNetwork;
    if (!recovery)
        return GenericXhciPhase::Deferred;
    // A present marker can describe a full network-capable module at the
    // same capsule path. Recovery must only assume bootstrap when absent.
    return marker == GenericNetworkMarker::Absent ? GenericXhciPhase::RecoveryBootstrap
                                                   : GenericXhciPhase::Disabled;
}

inline constexpr BootInstallScheduler GenericChooseScheduler(const BootInstallPolicy* policy) {
    return policy && BootInstallPolicyValid(*policy) ? policy->scheduler : BootInstallScheduler::Rr;
}

void GenericStartupLoadEarly(bool recovery, const BootInstallPolicy* policy);
void GenericStartupApplyScheduler();
void GenericStartupAfterCheckedStore();
bool GenericDesktopReady();

} // namespace brook
