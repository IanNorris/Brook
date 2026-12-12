// display_idle.cpp -- one display-idle preference, two backends (display_idle.h).
#include "display_idle.h"
#include "display_power.h"
#include "../../shared/brook_display_idle.h"
#include "serial.h"

namespace brook {

// Kernels without the NVIDIA display driver have no monitor-standby backend.
__attribute__((weak)) bool NvDispStandbySupported() { return false; }
__attribute__((weak)) bool NvDispStandbyEnabled() { return false; }
__attribute__((weak)) void NvDispStandbySetEnabled(bool) {}
__attribute__((weak)) uint32_t NvDispStandbySeconds() { return 0; }
__attribute__((weak)) void NvDispStandbySetSeconds(uint32_t) {}
__attribute__((weak)) void NvDispStandbyRequestWakeAll() {}
__attribute__((weak)) uint32_t NvDispStandbyBlankedHeads() { return 0; }

namespace {
// UINT32_MAX = no preference this boot. Sequentially consistent with the
// standby backend's ready flag (see NvDispStandby boot policy): a
// preference stored before the backend is ready is applied by the backend.
uint32_t g_preference = ~0u;
} // namespace

bool DisplayIdlePreference(uint32_t& seconds) {
    const uint32_t value = __atomic_load_n(&g_preference, __ATOMIC_SEQ_CST);
    if (value == ~0u) return false;
    seconds = value;
    return true;
}

const char* DisplayIdleBackend() {
    if (DisplayPowerGetIdle() >= 0) return "backlight";
    if (NvDispStandbySupported()) return "dp-standby";
    return "none";
}

int32_t DisplayIdleGet() {
    const int32_t backlight = DisplayPowerGetIdle();
    if (backlight >= 0) return backlight;
    if (NvDispStandbySupported())
        return NvDispStandbyEnabled() ? static_cast<int32_t>(NvDispStandbySeconds()) : 0;
    return -1;
}

bool DisplayIdleSet(uint32_t seconds) {
    if (seconds > BROOK_DISPLAY_IDLE_MAX) return false;
    __atomic_store_n(&g_preference, seconds, __ATOMIC_SEQ_CST);
    if (DisplayPowerGetIdle() >= 0) return DisplayPowerSetIdle(seconds);
    if (NvDispStandbySupported()) {
        if (seconds) NvDispStandbySetSeconds(seconds);
        NvDispStandbySetEnabled(seconds != 0);
        return true;
    }
    return false;
}

bool DisplayIdleWake(const char* who) {
    const char* backend = DisplayIdleBackend();
    bool ok = false;
    if (DisplayPowerGetIdle() >= 0) ok = DisplayPowerSetOn(true); // also restarts the idle timer
    else if (NvDispStandbySupported()) {
        NvDispStandbyRequestWakeAll();
        ok = true;
    }
    SerialPrintf("display: explicit wake by %s via %s: %s\n", who ? who : "unknown", backend,
                 ok ? "ok" : "failed");
    return ok;
}

bool DisplayIdleLit() {
    if (DisplayPowerGetIdle() >= 0) return DisplayPowerRead().on;
    if (NvDispStandbySupported()) return NvDispStandbyBlankedHeads() == 0;
    return true;
}

} // namespace brook
