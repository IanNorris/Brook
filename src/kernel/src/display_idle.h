#pragma once
// display_idle.h -- the one display-idle preference (Settings "Turn off the
// display", settings.ini display_idle_seconds) over two backends:
//   * Intel backlight (display_power.cpp): the Dell XPS 13 9343 panel PWM;
//   * DisplayPort monitor standby (nv_disp_live.cpp, RTX): DPCD D3 + relink.
// The first available backend serves the preference. Default on where a
// backend exists (backlight: BROOK_DISPLAY_IDLE_DEFAULT; standby: the image
// default / nv-display-standby). Only local input wakes the display
// (InputLatestLocalSequence; Ian, 12 Dec, answer 3): bridge input does not.
#include <stdint.h>
#include "../../shared/brook_display_idle.h"

namespace brook {

// Seconds of inactivity before the display turns off (0 = never), or -1 when
// no backend is available on this machine.
int32_t DisplayIdleGet();
// Apply and remember a preference (0 = never, up to BROOK_DISPLAY_IDLE_MAX).
// A backend that becomes ready later applies the remembered value.
bool DisplayIdleSet(uint32_t seconds);
// The preference set this boot (Settings restore or the Settings app).
bool DisplayIdlePreference(uint32_t& seconds);
// "backlight", "dp-standby" or "none".
const char* DisplayIdleBackend();

// Monitor-standby backend hooks (nv_disp_live.cpp on NVIDIA display kernels;
// weak "unsupported" defaults in display_idle.cpp elsewhere).
bool NvDispStandbySupported();
bool NvDispStandbyEnabled();
void NvDispStandbySetEnabled(bool on);
uint32_t NvDispStandbySeconds();
void NvDispStandbySetSeconds(uint32_t seconds);

} // namespace brook
