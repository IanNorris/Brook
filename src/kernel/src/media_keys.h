#pragma once
#include <stdint.h>

// Volume and media keys. The desktop key namespace (InputEvent::scanCode)
// carries these as their Linux evdev codes, which every client path
// (waylandd -> wl_keyboard, Xwayland, XF86Audio* keysyms) already expects.
namespace brook {

inline constexpr uint8_t SC_MUTE = 113;          // KEY_MUTE
inline constexpr uint8_t SC_VOLUMEDOWN = 114;    // KEY_VOLUMEDOWN
inline constexpr uint8_t SC_VOLUMEUP = 115;      // KEY_VOLUMEUP
inline constexpr uint8_t SC_NEXTSONG = 163;      // KEY_NEXTSONG
inline constexpr uint8_t SC_PLAYPAUSE = 164;     // KEY_PLAYPAUSE
inline constexpr uint8_t SC_PREVIOUSSONG = 165;  // KEY_PREVIOUSSONG
inline constexpr uint8_t SC_STOPCD = 166;        // KEY_STOPCD

inline bool IsVolumeKey(uint8_t scan) { return scan == SC_MUTE || scan == SC_VOLUMEDOWN || scan == SC_VOLUMEUP; }
inline bool IsMediaPlayerKey(uint8_t scan) { return scan >= SC_NEXTSONG && scan <= SC_STOPCD; }

// PS/2 set 1, E0-prefixed make code (release bit cleared) -> evdev, or 0.
inline uint8_t Ps2E0MediaKey(uint8_t code)
{
    switch (code) {
    case 0x20: return SC_MUTE;
    case 0x2E: return SC_VOLUMEDOWN;
    case 0x30: return SC_VOLUMEUP;
    case 0x22: return SC_PLAYPAUSE;
    case 0x19: return SC_NEXTSONG;
    case 0x10: return SC_PREVIOUSSONG;
    case 0x24: return SC_STOPCD;
    default: return 0;
    }
}

// HID Consumer page (0x0C) usage -> evdev, or 0. Includes the Play / Pause
// pair and Scan usages some remotes send instead of Play/Pause and Next.
inline uint8_t HidConsumerMediaKey(uint16_t usage)
{
    switch (usage) {
    case 0xE2: return SC_MUTE;
    case 0xEA: return SC_VOLUMEDOWN;
    case 0xE9: return SC_VOLUMEUP;
    case 0xCD: return SC_PLAYPAUSE;
    case 0xB0: return SC_PLAYPAUSE;      // Play
    case 0xB1: return SC_PLAYPAUSE;      // Pause
    case 0xB5: return SC_NEXTSONG;
    case 0xB6: return SC_PREVIOUSSONG;
    case 0xB7: return SC_STOPCD;
    case 0xCC: return SC_STOPCD;         // Stop/Eject
    default: return 0;
    }
}

// HID Keyboard page volume usages, which some boot keyboards (and QEMU's
// usb-kbd) report in the ordinary key array.
inline uint8_t HidKeyboardMediaKey(uint8_t usage)
{
    switch (usage) {
    case 0x7F: return SC_MUTE;
    case 0x80: return SC_VOLUMEUP;
    case 0x81: return SC_VOLUMEDOWN;
    default: return 0;
    }
}

} // namespace brook
