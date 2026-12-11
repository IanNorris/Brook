#pragma once
#include "../boot_protocol/boot_protocol.h"
#include "boot_catalog.h"
#include "feature_flags.h"
#include "stick_set.h"
#include "stick_slots.h"

namespace brook::features {

enum class Trial2cPreset { None, All, AttendedFour, WithoutScheduler, WithoutGlass, WithoutDrm };

inline Trial2cPreset DecodeTrial2cPreset(char marker)
{
    switch (marker) {
    case '1': return Trial2cPreset::All;
    case '4': return Trial2cPreset::AttendedFour;
    case 'a': return Trial2cPreset::WithoutScheduler;
    case 'b': return Trial2cPreset::WithoutGlass;
    case 'c': return Trial2cPreset::WithoutDrm;
    default: return Trial2cPreset::None;
    }
}

inline const char* Trial2cPresetLabel(Trial2cPreset preset)
{
    switch (preset) {
    case Trial2cPreset::All: return "2c";
    case Trial2cPreset::AttendedFour: return "2c-attended-four";
    case Trial2cPreset::WithoutScheduler: return "2d-a";
    case Trial2cPreset::WithoutGlass: return "2d-b";
    case Trial2cPreset::WithoutDrm: return "2d-c";
    case Trial2cPreset::None: return "none";
    }
    return "none";
}

// Kept gen-40 admissions common to the four December 3 reference runs.
// A reverted group leaves the original image path in charge. In particular,
// supplying an explicit "4k" value would enable the GPU page experiment.
struct Trial2cSetting { const char* name; const char* value; Trial2cPreset omit; };
inline constexpr Trial2cSetting kTrial2cSettings[] = {
    {"nv-drm-pages", "2m", Trial2cPreset::WithoutDrm},
    {"nv-glass-fullscreen-copy", "off", Trial2cPreset::WithoutGlass},
    {"nv-glass-extra-scanout", "on", Trial2cPreset::WithoutGlass},
    {"wayland-shm-damage", "on", Trial2cPreset::WithoutGlass},
    {"nv-glass-regional-draw", "on", Trial2cPreset::WithoutGlass},
    {"nv-xwayland-dri3", "on", Trial2cPreset::None},
    {"nv-drm-compression", "on", Trial2cPreset::WithoutDrm},
    {"nv-glass-fast-release", "off", Trial2cPreset::WithoutGlass},
    {"sched-yield-fast", "on", Trial2cPreset::WithoutScheduler},
    {"sched-wake-idle", "off", Trial2cPreset::WithoutScheduler},
    {"scheduler-policy", "eevdf", Trial2cPreset::None},
    {"sched-yield-native", "on", Trial2cPreset::WithoutScheduler},
    {"nv-aux-frame-unlock", "on", Trial2cPreset::WithoutGlass},
    {"nv-glass-import-cache", "on", Trial2cPreset::None},
};

// An attended four-feature trial keeps its baseline when the exact managed
// ROOT is later confirmed. Other legacy selectors keep their prior scope.
inline bool Trial2cConfirmedAttendedScope(const BootProtocol* protocol, Trial2cPreset preset)
{
    if (preset != Trial2cPreset::AttendedFour || !BootHasBootStick(protocol)) return false;
    const auto& stick = protocol->bootStick;
    constexpr uint32_t otherRoutes = BootTimingCatalog | BootTimingRecovery |
                                     BootTimingGuardSlot | BootTimingGuardEmergency;
    return stick.volumeValid == 1 && stick.set == (BROOK_STICK_ROOT | BROOK_STICK_MANAGED) &&
           stick.trial == BROOK_STICK_TRIAL_NONE && !(protocol->timing.flags & otherRoutes);
}

inline bool Trial2cBootScope(const BootProtocol* protocol)
{
    if (!BootHasBootStick(protocol)) return false;
    const auto& stick = protocol->bootStick;
    if (stick.volumeValid != 1) return false;
    // With an exact managed PREV selection, UNCONFIRMED describes the pending
    // ROOT, not the fallback whose SET digest LoadManaged independently checked.
    if (stick.set == (BROOK_STICK_PREV | BROOK_STICK_MANAGED)) {
        constexpr uint32_t otherRoutes = BootTimingCatalog | BootTimingFeatureFiles | BootTimingRecovery |
                                         BootTimingGuardSlot | BootTimingGuardEmergency;
        return !(protocol->timing.flags & otherRoutes) &&
               (stick.trial == BROOK_STICK_TRIAL_NONE || stick.trial == BROOK_STICK_TRIAL_UNCONFIRMED);
    }
    if (stick.trial != BROOK_STICK_TRIAL_STARTED) return false;
    if (stick.set == BROOK_STICK_ROOT || stick.set == (BROOK_STICK_ROOT | BROOK_STICK_MANAGED))
        return true;
    return stick.set == 4 && (protocol->timing.flags & BootTimingCatalog) &&
        protocol->bootCatalog.id && protocol->bootCatalog.trial &&
        protocol->bootCatalog.platform == BROOK_BOOT_CATALOG_RTX;
}

inline Text Trial2cImageDefault(const char* name, Platform platform, Phase phase, Trial2cPreset preset)
{
    if (preset == Trial2cPreset::None) return {};
    const Text key{name, Length(name)};
    if (preset == Trial2cPreset::AttendedFour &&
        !Matches(key, "nv-drm-pages") && !Matches(key, "nv-drm-compression") &&
        !Matches(key, "nv-xwayland-dri3") && !Matches(key, "nv-glass-regional-draw")) return {};
    const auto index = Lookup(key);
    if (index == kFlagCount) return {};
    const auto& flag = kFlags[index];
    if (flag.phase != phase || (flag.platform != Platform::Any && flag.platform != platform)) return {};
    for (const auto& setting : kTrial2cSettings)
        if (setting.omit != preset && Matches(key, setting.name)) return {setting.value, Length(setting.value)};
    return {};
}

inline Text Trial2cBootValue(const Config& journal, const char* name, Platform platform,
                             Phase phase, Trial2cPreset preset, bool safe)
{
    if (safe) return {};
    const auto saved = BootOverride(journal, name, platform, phase);
    return saved.data ? saved : Trial2cImageDefault(name, platform, phase, preset);
}

} // namespace brook::features
