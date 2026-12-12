// IA-32 entry runtime flag decision (ia32_policy.h).
#include "ia32_policy.h"
#include <cassert>
#include <cstdio>

using namespace brook;

int main() {
    // Default: auto (opens when 32-bit userland starts).
    static_assert(Ia32ModeFor(false, false, false) == Ia32Mode::Auto);
    // The signed-initrd off switch wins over everything.
    static_assert(Ia32ModeFor(true, false, false) == Ia32Mode::Off);
    static_assert(Ia32ModeFor(true, true, false) == Ia32Mode::Off);
    // Settings can only switch it off.
    static_assert(Ia32ModeFor(false, false, true) == Ia32Mode::Off);
    // The initrd on marker (QEMU tests) outranks Settings off.
    static_assert(Ia32ModeFor(false, true, true) == Ia32Mode::On);
    // Requests enable it unless off, and only when compiled in.
    static_assert(Ia32RequestEnables(true, Ia32Mode::Auto) && Ia32RequestEnables(true, Ia32Mode::On));
    static_assert(!Ia32RequestEnables(true, Ia32Mode::Off) && !Ia32RequestEnables(false, Ia32Mode::On));
    std::puts("test_ia32_policy: ok");
}
