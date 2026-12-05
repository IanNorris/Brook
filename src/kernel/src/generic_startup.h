#pragma once

#include "boot_protocol/boot_install_policy.h"
#include <stddef.h>

namespace brook {

inline constexpr char GenericEarlyNetworkPath[] = "/etc/early-network";
inline constexpr char GenericInstalledXhciPath[] = "/nix/boot/drivers/XHCI.MOD";
inline constexpr char GenericInstalledBootDir[] = "/nix/boot";
inline constexpr char GenericInstalledInitPath[] = "/nix/boot/INIT.RC";
inline constexpr char GenericInstalledShellPath[] = "/nix/boot/CWSHELL.ELF";
inline constexpr char GenericInstalledSupervisorPath[] = "/nix/boot/VKSUP.ELF";
inline constexpr char GenericInstalledBashPath[] = "/nix/profile/bin/bash";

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
