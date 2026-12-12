// One display-idle preference over two backends (display_idle.h): the Intel
// backlight (Dell) and DisplayPort monitor standby (RTX), with fakes.
#include "display_idle.h"
#include "../../shared/brook_display_idle.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
bool backlightReady = false;
uint32_t backlightSeconds = 0;
bool standbyReady = false, standbyOn = false;
uint32_t standbySeconds = 600;
} // namespace

namespace brook {
int32_t DisplayPowerGetIdle() { return backlightReady ? static_cast<int32_t>(backlightSeconds) : -1; }
bool DisplayPowerSetIdle(uint32_t seconds) { backlightSeconds = seconds; return true; }
bool NvDispStandbySupported() { return standbyReady; }
bool NvDispStandbyEnabled() { return standbyOn; }
void NvDispStandbySetEnabled(bool on) { standbyOn = on; }
uint32_t NvDispStandbySeconds() { return standbySeconds; }
void NvDispStandbySetSeconds(uint32_t seconds) { standbySeconds = seconds; }
} // namespace brook

using namespace brook;

int main() {
    // No backend (QEMU, headless): the Settings row is hidden (-1).
    uint32_t pref = 0;
    assert(DisplayIdleGet() == -1 && !std::strcmp(DisplayIdleBackend(), "none"));
    assert(!DisplayIdlePreference(pref));
    // The restore before a backend is ready is remembered.
    assert(!DisplayIdleSet(300));
    assert(DisplayIdlePreference(pref) && pref == 300);
    assert(!DisplayIdleSet(BROOK_DISPLAY_IDLE_MAX + 1));
    assert(DisplayIdlePreference(pref) && pref == 300);

    // Dell: the backlight backend, default on (BROOK_DISPLAY_IDLE_DEFAULT).
    backlightReady = true;
    backlightSeconds = BROOK_DISPLAY_IDLE_DEFAULT;
    assert(DisplayIdleGet() == BROOK_DISPLAY_IDLE_DEFAULT);
    assert(DisplayIdleSet(900) && backlightSeconds == 900 && DisplayIdleGet() == 900);
    assert(DisplayIdleSet(0) && DisplayIdleGet() == 0);
    // Standby stays untouched while the backlight serves the preference.
    standbyReady = true;
    standbyOn = true;
    assert(DisplayIdleSet(60) && backlightSeconds == 60 && standbySeconds == 600 && standbyOn);
    backlightReady = false;

    // RTX: monitor standby, on by default (image default) after 10 minutes.
    assert(DisplayIdleGet() == 600);
    assert(DisplayIdleSet(1800) && standbyOn && standbySeconds == 1800 && DisplayIdleGet() == 1800);
    // "Never" turns standby off and keeps the last timeout for re-enable.
    assert(DisplayIdleSet(0) && !standbyOn && standbySeconds == 1800 && DisplayIdleGet() == 0);
    assert(DisplayIdleSet(300) && standbyOn && DisplayIdleGet() == 300);
    assert(DisplayIdlePreference(pref) && pref == 300);
    std::puts("test_display_idle: ok");
}
