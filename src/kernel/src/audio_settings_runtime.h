#pragma once
#include <stdint.h>

namespace brook {
// Desktop session start (window manager activation): restore the saved
// master volume and mute from ~/.config/brook/audio.json, or the default
// (30%, unmuted) when there is none, then start the debounced saver.
// Without a persistent ~/.config/brook the boot level is left unchanged.
void AudioSettingsRestore();
// Shutdown, before writeback stops: write any pending change now and stop
// the saver.
void AudioSettingsFlush();
struct AudioSettingsStatus { bool active, pending; uint32_t saves, failures; };
AudioSettingsStatus AudioSettingsReadStatus();
}
