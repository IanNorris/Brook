#pragma once
// ia32_policy.h -- the IA-32 (mixed-mode compat) entry as a runtime flag.
// Compiled into every profile (BROOK_IA32_ENTRY defaults ON); disabled at
// boot. While disabled the compat CS descriptor is not present and int 0x80
// has DPL 0, so a 64-bit process cannot reach the compat entry (#NP/#GP).
//
// Auto (default): enabled the first time 32-bit userland starts (a Steam
// launch path exec), i.e. on where 32-bit userland is installed and used.
// Off switch: /etc/ia32-entry-off in the signed initrd, or Settings
// `ia32-entry=off` (boot feature; off only, Settings can never force it on).
// /etc/ia32-entry-on in the signed initrd enables it at boot (QEMU tests).
// Enabling is one-way for the boot. Ian, 12 Dec, answer 6.
#include <stddef.h>

namespace brook {

enum class Ia32Mode { Auto, Off, On };

// Pure decision (host-tested): the signed initrd outranks Settings, and
// Settings can only switch the entry off.
constexpr Ia32Mode Ia32ModeFor(bool offMarker, bool onMarker, bool settingsOff) {
    if (offMarker) return Ia32Mode::Off;
    if (onMarker) return Ia32Mode::On;
    return settingsOff ? Ia32Mode::Off : Ia32Mode::Auto;
}
// Whether a request (32-bit userland starting) enables the entry.
constexpr bool Ia32RequestEnables(bool compiled, Ia32Mode mode) {
    return compiled && mode != Ia32Mode::Off;
}
const char* Ia32ModeName(Ia32Mode mode);

// Kernel (ia32_policy.cpp).
void Ia32EntryBootPolicy();               // once, after the initrd is mounted
bool Ia32EntryRequest(const char* reason); // enable unless switched off
bool Ia32EntryEnabled();
// Present the compat CS and open int 0x80 (idt.cpp when compiled in; a weak
// "unavailable" default otherwise).
bool Ia32EntryArm();

} // namespace brook
