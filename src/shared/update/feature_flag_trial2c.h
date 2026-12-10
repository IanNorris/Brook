#pragma once
#include "../boot_protocol/boot_protocol.h"
#include "boot_catalog.h"
#include "feature_flags.h"
#include "stick_set.h"
#include "stick_slots.h"

namespace brook::features {

// Kept gen-40 admissions common to the four December 3 reference runs.
struct Trial2cSetting { const char* name; const char* value; };
inline constexpr Trial2cSetting kTrial2cSettings[] = {
    {"nv-drm-pages", "2m"},
    {"nv-glass-fullscreen-copy", "off"},
    {"nv-glass-extra-scanout", "on"},
    {"wayland-shm-damage", "on"},
    {"nv-glass-regional-draw", "on"},
    {"nv-xwayland-dri3", "on"},
    {"nv-drm-compression", "on"},
    {"nv-glass-fast-release", "off"},
    {"sched-yield-fast", "on"},
    {"sched-wake-idle", "off"},
    {"scheduler-policy", "eevdf"},
    {"sched-yield-native", "on"},
    {"nv-aux-frame-unlock", "on"},
    {"nv-glass-import-cache", "on"},
};

inline bool Trial2cBootScope(const BootProtocol* protocol)
{
    if (!BootHasBootStick(protocol)) return false;
    const auto& stick = protocol->bootStick;
    if (stick.volumeValid != 1 || stick.trial != BROOK_STICK_TRIAL_STARTED) return false;
    // LoadManaged tags the selector. Accept exactly its ROOT encoding
    // without accepting the separately encoded rollback slots.
    if (stick.set == BROOK_STICK_ROOT || stick.set == (BROOK_STICK_ROOT | BROOK_STICK_MANAGED))
        return true;
    return stick.set == 4 && (protocol->timing.flags & BootTimingCatalog) &&
        protocol->bootCatalog.id && protocol->bootCatalog.trial &&
        protocol->bootCatalog.platform == BROOK_BOOT_CATALOG_RTX;
}

inline Text Trial2cImageDefault(const char* name, Platform platform, Phase phase, bool enabled)
{
    if (!enabled) return {};
    const Text key{name, Length(name)};
    const auto index = Lookup(key);
    if (index == kFlagCount) return {};
    const auto& flag = kFlags[index];
    if (flag.phase != phase || (flag.platform != Platform::Any && flag.platform != platform)) return {};
    for (const auto& setting : kTrial2cSettings)
        if (Matches(key, setting.name)) return {setting.value, Length(setting.value)};
    return {};
}

inline Text Trial2cBootValue(const Config& journal, const char* name, Platform platform,
                             Phase phase, bool scopedImage, bool safe)
{
    if (safe) return {};
    const auto saved = BootOverride(journal, name, platform, phase);
    return saved.data ? saved : Trial2cImageDefault(name, platform, phase, scopedImage);
}

} // namespace brook::features
