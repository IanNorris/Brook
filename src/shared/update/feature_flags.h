#pragma once
#include <stdint.h>
#include "payload.h"

namespace brook::features {

enum class Phase { Boot, Runtime };
enum class Platform { Any, Nvidia, Intel };
enum class Kind { Switch, Choice, Unsigned, Programs };
// Phase is storage and boot admission. Application describes the control
// route that Settings and the signed feature transaction actually support.
enum class ApplyKind { Reboot, Live, Restart, Unavailable };
enum class LiveControl {
    None, NvidiaPerfHold, NvidiaHoldLimit, NvidiaGpuStats, NvidiaAuxFrameUnlock, NvidiaGlassImportCache,
    NvidiaDisplayStandby, NvidiaDisplayStandbyMinutes, NvidiaGlassPriority, NvidiaGlassLightPresent,
};

constexpr bool NvidiaAuxLiveControl(LiveControl control) {
    return control == LiveControl::NvidiaAuxFrameUnlock || control == LiveControl::NvidiaGlassImportCache;
}

struct Flag {
    const char* name;
    const char* description;
    Phase phase;
    Platform platform;
    Kind kind;
    const char* currentDefault;
    const char* rtxDailyDefault; // null inherits currentDefault
    const char* choices;        // choices are separated by '|'
    uint32_t limit;
    ApplyKind application = ApplyKind::Reboot;
    LiveControl control = LiveControl::None;
    const char* process = nullptr;
    bool fixedImageDefault = false; // The consumer uses currentDefault without an image marker.
    enum class ImagePolicy { Unreported, LockWatchMarker };
    ImagePolicy imagePolicy = ImagePolicy::Unreported;
};

// Defaults for the authoritative integrated RTX profile are from i29pb16.
// Generic images retain the policies of their respective existing consumers.
inline constexpr Flag kFlags[] = {
    {"nv-drm-bar1-mode", "CPU mapping of NVIDIA VRAM", Phase::Boot, Platform::Nvidia,
     Kind::Choice, "legacy", "pool", "legacy|strict|pool|aperture", 0},
    {"nv-drm-bar1-programs", "Programs allowed to use the BAR1 pool", Phase::Boot, Platform::Nvidia,
     Kind::Programs, "", "bg3", nullptr, 256},
    {"nv-drm-bar1-max-bo-kib", "Maximum single BAR1 pool allocation in KiB", Phase::Boot, Platform::Nvidia,
     Kind::Unsigned, "0", "16384", nullptr, 49152},
    {"nv-drm-pages", "Maximum NVIDIA VRAM GPU page size", Phase::Boot, Platform::Nvidia,
     Kind::Choice, "4k", nullptr, "4k|64k|2m", 0},
    {"nv-drm-completion-irq", "NVIDIA fence completion interrupt", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-drm-gart-l2cache", "GPU caching for TU104 system-memory buffers", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "on", nullptr, nullptr, 0},
    {"nv-drm-tiled-bo", "Advertise tiled NVIDIA buffer allocations", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-glass", "NVIDIA hardware desktop compositor on a provisioned image", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", "on", nullptr, 0},
    // 18 Dec (Ian): live since T34. The Glass channel always gets its own group; this switch sets
    // interleave high + 2 ms timeslice (on) or RM's defaults (off) on the running group. The
    // /etc/nv-glass-priority marker stays the image default. `nv-gsp glass priority on|off|status`.
    {"nv-glass-priority", "Prioritize desktop compositor GPU submissions", Phase::Runtime, Platform::Nvidia,
     Kind::Switch, "off", "on", nullptr, 0, ApplyKind::Live, LiveControl::NvidiaGlassPriority},
    {"nv-gpu-perf-hold", "NVIDIA performance-level hold policy", Phase::Runtime, Platform::Nvidia,
     Kind::Choice, "display", nullptr, "off|display|busy", 0, ApplyKind::Live, LiveControl::NvidiaPerfHold},
    {"nv-gpu-perf-hold-min", "Maximum continuous performance hold in minutes", Phase::Runtime, Platform::Nvidia,
     Kind::Unsigned, "0", nullptr, nullptr, 240, ApplyKind::Live, LiveControl::NvidiaHoldLimit},
    {"nv-disp-underflow", "NVIDIA display underflow policy", Phase::Boot, Platform::Nvidia,
     Kind::Choice, "red", nullptr, "off|red", 0, ApplyKind::Unavailable},
    {"nv-disp-usage-bounds", "Experimental head-1 NVIDIA scanout budgets", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-disp-rm", "Experimental RM display ownership with firmware scanout", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-dp-reconnect", "Recover a lost DisplayPort link without rebooting", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "on", nullptr, nullptr, 0},
    {"nv-drm-gpu-stats", "NVIDIA job timing and occupancy counters", Phase::Runtime, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0, ApplyKind::Live, LiveControl::NvidiaGpuStats},
    {"dell-gpu-prompt-wake", "Prompt Intel GPU completion wakeups", Phase::Boot, Platform::Intel,
     Kind::Switch, "on", nullptr, nullptr, 0},
    {"page-cache", "Unified file content cache", Phase::Boot, Platform::Any,
     Kind::Switch, "off", nullptr, nullptr, 0, ApplyKind::Unavailable},
    {"page-cache-writes", "Unified page cache writeback", Phase::Boot, Platform::Any,
     Kind::Switch, "off", nullptr, nullptr, 0, ApplyKind::Unavailable},
    {"storage-barriers", "Flush between durable storage checkpoint phases", Phase::Boot, Platform::Any,
     Kind::Switch, "on", nullptr, nullptr, 0, ApplyKind::Unavailable},
    {"ext2-stream-io", "Sequential read-ahead on ext2", Phase::Boot, Platform::Any,
     Kind::Switch, "off", "on", nullptr, 0},
    {"ext2-writeback-mib", "Ext2 write-behind memory budget in MiB", Phase::Boot, Platform::Any,
     Kind::Unsigned, "0", "16", nullptr, 16},
    {"usb-uas", "USB Attached SCSI on the validated USB system disk", Phase::Boot, Platform::Any,
     Kind::Switch, "off", "on", nullptr, 0},
    {"nv-glass-fullscreen-copy", "Copy an unobscured fullscreen GPU client directly to the NVIDIA display ring",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-glass-direct-scanout", "Scan out eligible fullscreen NVIDIA client buffers without copying",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-glass-extra-scanout", "Give NVIDIA Glass three scanout slots per display",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    {"lock-watch", "Record long kernel lock holds", Phase::Boot, Platform::Any,
     Kind::Switch, "off", nullptr, nullptr, 0, ApplyKind::Reboot, LiveControl::None,
     nullptr, false, Flag::ImagePolicy::LockWatchMarker},
    {"wayland-shm-damage", "Retain unchanged Wayland shared-memory frames", Phase::Boot, Platform::Any,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"firefox-rtx-gpu", "Try Firefox WebRender on NVIDIA EGL", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-glass-regional-draw", "Limit NVIDIA Glass drawing to changed pixels", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-xwayland-dri3", "Direct Xwayland Vulkan presentation through NVIDIA Glass",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    // Admitted only with nv-drm-pages 64k or 2m and RM's 1:1 comptag policy (nv_compression.h).
    {"nv-drm-compression", "NVIDIA colour and depth compression (needs 64k or 2m pages)",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    // int30j: Glass returns a composed window's older buffers (wl_buffer.release, so Xwayland's
    // PresentIdleNotify) and sends PRESENTED once the composite completes, instead of after the
    // scanout slot, CE copy and flip; a busy slot is retried every millisecond, not with backoff.
    {"nv-glass-fast-release", "Return game buffers as soon as NVIDIA Glass has composed them",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    // int30l (Ian, 2 Dec): Glass backdrop blur (desktop transparency) is on by default on GPU
    // machines; "off" is the opaque control for frame-time comparisons.
    {"nv-glass-blur", "Desktop transparency (NVIDIA Glass backdrop blur)",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "on", nullptr, nullptr, 0},
    // int30n: NVIDIA Glass composes a window's new GPU buffer only once the app's render of it
    // has finished, keeping the previous complete frame meanwhile (as mutter/KWin/wlroots do), so
    // a game that presents before its render completes no longer stalls every desktop frame.
    // "off" is the A/B control: Glass waits for the unfinished render inside its own frame.
    {"nv-glass-latch-ready", "Show a game's new frame only once it has finished rendering (NVIDIA Glass)",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "on", nullptr, nullptr, 0},
    // int30p: sched_yield returns at once when nothing else is queued, and hands a queued peer
    // to an idle CPU instead of switching (BG3's job system yields ~15k times a second).
    // "off" is the A/B control (every yield takes the ready lock and switches to any queued peer).
    // Runtime: `sched yield-fast on|off` (debug bridge or kernel shell).
    {"sched-yield-fast", "Cheap sched_yield: no switch when idle CPUs can run the waiting threads",
     Phase::Boot, Platform::Any, Kind::Switch, "on", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    // int30p: wakeups and requeues kick an idle CPU chosen SMT- and cache-aware (prefer the task's
    // last CPU, then a fully idle core, never the BSP if avoidable) instead of the lowest-numbered
    // idle CPU; preempted/yielded tasks requeued while CPUs idle are pulled at once.
    // Runtime: `sched wake-idle on|off`.
    {"sched-wake-idle", "Wake threads on an idle core (SMT-aware) and pull queued work to idle CPUs at once",
     Phase::Boot, Platform::Any, Kind::Switch, "on", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"nmi-hard-lockup", "Capture stalled CPUs with the NMI watchdog",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"highres-deadline", "Wake short monotonic waits using a high-resolution timer",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0},
    {"scheduler-policy", "Boot scheduler policy (requires the EEVDF module for eevdf)",
     Phase::Boot, Platform::Nvidia, Kind::Choice, "eevdf", nullptr, "rr|eevdf", 0},
    {"nv-glass-vblank-clock", "Phase-lock Wayland frame ticks to NVIDIA Glass flip feedback",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    {"ext2-reclaimable", "Count clean ext2 read buffers as available and reclaim them under pressure",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0},
    {"sched-yield-native", "Use the native sched_yield dispatch fast path",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"nv-aux-frame-unlock", "Release NVIDIA AUX ownership while waiting for frame copies",
     Phase::Runtime, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Live, LiveControl::NvidiaAuxFrameUnlock},
    {"nv-glass-import-cache", "Retain NVIDIA Glass GPU imports across frames",
     Phase::Runtime, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Live, LiveControl::NvidiaGlassImportCache},
    // 18 Dec (Ian): T34 light present. A focused opaque fullscreen game covering one head is
    // copied by the copy engine straight into that head's scanout slot (no graphics-engine
    // composite); the sibling head's damage alone is composed.
    // 20 Dec: on by default (T37 BG3: head 0 56.6/s vs 50/s composed, +2.3 game upd/s,
    // -0.9 GPU ms/upd, 18,171 copies with 0 failures; handoff 0.18 ms vs 6.8-11.3 ms).
    // Safe boot keeps it off. `desktop present light on|off|status`.
    {"nv-glass-light-present", "Copy a fullscreen game to its display with the copy engine instead of compositing it",
     Phase::Runtime, Platform::Nvidia, Kind::Switch, "on", nullptr, nullptr, 0,
     ApplyKind::Live, LiveControl::NvidiaGlassLightPresent},
    // 3 Dec (Ian): rain on the Glass material, its intensity following system load; no drawing
    // or redraws at idle. "off" removes the effect entirely. Runtime: /tmp/brook-glass-rain.
    {"glass-rain", "Rain on glass surfaces that follows system load (Glass renderer)",
     Phase::Boot, Platform::Any, Kind::Switch, "on", nullptr, nullptr, 0},
    {"tpm-orderly-shutdown", "Prepare the TPM for an orderly shutdown after storage is flushed",
     Phase::Boot, Platform::Any, Kind::Switch, "on", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    // 9 Dec (Ian D1/D3): a kill switch, not the toggle. Snow is chosen live in Settings >
    // Appearance > Weather; the renderer creates its pipelines only when Snow is first chosen.
    // "off" never creates them. Unset follows the image: on for the RTX Glass compositor (the
    // supervisor applies it), off elsewhere (the Intel lite tier is not shipped).
    {"glass-snow", "Snow on windows (supported Vulkan compositor)",
     Phase::Boot, Platform::Any, Kind::Switch, "off", "on", nullptr, 0},
    {"logical-file-io", "Attribute accepted file bytes to the writing process group",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"flight-recorder", "Keep bounded recent CPU samples for physical Super+Shift+P local saves",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0},
    {"nv-dp-idle", "Turn off the DisplayPort monitor after inactivity (minutes)",
     Phase::Boot, Platform::Nvidia, Kind::Choice, "off", nullptr, "off|5|10|30", 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"nv-dp-trace", "Trace DisplayPort recovery and the first frame after reconnect", Phase::Boot, Platform::Nvidia,
     Kind::Switch, "off", nullptr, nullptr, 0},
    // 11 Dec: DPCD sink-power standby (D3) with relink on wake; nv_display_standby.h.
    {"nv-display-standby", "Put DisplayPort monitors in standby after inactivity", Phase::Runtime, Platform::Nvidia,
     Kind::Switch, "on", nullptr, nullptr, 0, ApplyKind::Live, LiveControl::NvidiaDisplayStandby},
    {"display-standby-minutes", "Minutes of inactivity before monitor standby", Phase::Runtime, Platform::Nvidia,
     Kind::Choice, "10", nullptr, "1|5|10|15|30", 0, ApplyKind::Live, LiveControl::NvidiaDisplayStandbyMinutes},
    {"nv-glass-occluded-throttle", "Slow frame callbacks for fully covered or minimized windows",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
    // Settings override of a non-security platform quirk (platform/quirks.h):
    // auto follows the hardware match, on/off force it.
    {"quirk-lapic-timer-lost-deep-cstate", "Idle with HLT where the LAPIC timer stops in deep C-states",
     Phase::Boot, Platform::Any, Kind::Choice, "auto", nullptr, "auto|on|off", 0},
    {"quirk-ctrl-alt-del-shutdown-prompt", "Ctrl+Alt+Del opens the shutdown prompt (auto: on the Dell)",
     Phase::Boot, Platform::Any, Kind::Choice, "auto", nullptr, "auto|on|off", 0},
    // IA-32 compat entry (ia32_policy.h): auto enables it when 32-bit userland
    // starts; Settings can only switch it off.
    {"ia32-entry", "Run 32-bit programs (Steam); off closes the compat entry",
     Phase::Boot, Platform::Any, Kind::Choice, "auto", nullptr, "auto|off", 0},
    // 11 Dec, BRKVOL1 (docs/brkvol1-format.md). Both inert unless the kernel was
    // built with BROOK_VOLUME_ENCRYPTION=ON, which no hardware set enables.
    {"volume-encryption", "Unlock and mount BRKVOL1 encrypted data partitions (experimental kernels only)",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"tpm-seal", "Measure the update authority into PCR 12 and unlock data volumes with the TPM",
     Phase::Boot, Platform::Any, Kind::Switch, "off", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    // 13 Dec: removable volumes (volumes.cpp). Read-only /media/<label> mounts
    // and USB hotplug; read-write only for UUIDs in /etc/brook-volumes-rw.
    {"volume-automount", "Mount USB sticks and other removable volumes read-only in /media",
     Phase::Boot, Platform::Any, Kind::Switch, "on", nullptr, nullptr, 0,
     ApplyKind::Reboot, LiveControl::None, nullptr, true},
    {"nv-drm-zcull-ctxsw", "Experimental separate Zcull context-switch buffers for NVIDIA render channels",
     Phase::Boot, Platform::Nvidia, Kind::Switch, "off", nullptr, nullptr, 0},
};

constexpr BrookUpdateSize kFlagCount = sizeof(kFlags) / sizeof(kFlags[0]);
constexpr bool Supports(const Flag& flag, bool nvidia, bool intel) {
    return flag.platform == Platform::Any ||
           (flag.platform == Platform::Nvidia ? nvidia : intel);
}

constexpr bool RegistryHasApplyRoutes() {
    for (const auto& flag : kFlags) {
        if (flag.application == ApplyKind::Live && flag.control == LiveControl::None) return false;
        if (flag.application != ApplyKind::Live && flag.control != LiveControl::None) return false;
        if ((flag.application == ApplyKind::Restart) != bool(flag.process)) return false;
    }
    return true;
}
static_assert(RegistryHasApplyRoutes());
struct Text {
    const char* data = nullptr;
    BrookUpdateSize size = 0;
};
inline BrookUpdateSize Length(const char* s) {
    BrookUpdateSize n = 0;
    while (s[n]) ++n;
    return n;
}
inline bool Matches(Text text, Text other) {
    if (text.size != other.size) return false;
    for (BrookUpdateSize i = 0; i < text.size; ++i)
        if (text.data[i] != other.data[i]) return false;
    return true;
}
inline bool Matches(Text text, const char* literal) {
    return Matches(text, Text{literal, Length(literal)});
}
inline bool DifferentFromImageDefault(Text requested, Text imageDefault) {
    return requested.data && imageDefault.data && !Matches(requested, imageDefault);
}
inline bool ResolveBootSwitch(Text requested, bool imageDefault) {
    return requested.data ? Matches(requested, "on") : imageDefault;
}
inline const char* Default(const Flag& flag, bool rtxDaily) {
    return rtxDaily && flag.rtxDailyDefault ? flag.rtxDailyDefault : flag.currentDefault;
}
inline BrookUpdateSize Lookup(Text name) {
    for (BrookUpdateSize i = 0; i < kFlagCount; ++i)
        if (Matches(name, kFlags[i].name)) return i;
    return kFlagCount;
}
inline bool ProgramChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
}
inline bool ValidateValue(const Flag& flag, Text value) {
    switch (flag.kind) {
    case Kind::Switch:
        return Matches(value, "on") || Matches(value, "off");
    case Kind::Choice:
        for (const char* p = flag.choices; *p;) {
            const char* end = p;
            while (*end && *end != '|') ++end;
            if (Matches(value, Text{p, BrookUpdateSize(end - p)})) return true;
            p = *end ? end + 1 : end;
        }
        return false;
    case Kind::Unsigned: {
        if (!value.size || (value.size > 1 && value.data[0] == '0')) return false;
        uint64_t number = 0;
        for (BrookUpdateSize i = 0; i < value.size; ++i) {
            const char c = value.data[i];
            if (c < '0' || c > '9') return false;
            number = number * 10 + (c - '0');
            if (number > flag.limit) return false;
        }
        return true;
    }
    case Kind::Programs: {
        if (value.size > flag.limit) return false;
        BrookUpdateSize part = 0;
        for (BrookUpdateSize i = 0; i < value.size; ++i) {
            const char c = value.data[i];
            if (c == ',') {
                if (!part) return false;
                part = 0;
            } else if (!ProgramChar(c) || ++part > 64) {
                return false;
            }
        }
        return !value.size || part != 0;
    }
    }
    return false;
}

// A configuration points into its validated immutable backing record.
// An empty present value is distinct from an absent key.
enum class Origin { Image, LocalDesktop, SignedRemote };
struct Config {
    Origin origin = Origin::Image;
    uint64_t generation = 0;
    uint64_t requestedAt = 0;
    Text actor;
    Text saved[kFlagCount]{};
    unsigned unrecognized = 0;
    const uint8_t* raw = nullptr;
    BrookUpdateSize bytes = 0;
};
// Consumers keep their existing image defaults when this lookup is absent.
inline Text BootOverride(const Config& config, const char* name, Platform platform, Phase phase = Phase::Boot) {
    const auto index = Lookup({name, Length(name)});
    if (index == kFlagCount) return {};
    const auto& flag = kFlags[index];
    if (flag.phase != phase || (flag.platform != Platform::Any && flag.platform != platform))
        return {};
    return config.saved[index];
}
enum class Error { None, Missing, Format, Target, Signature, Checksum, Key, Value, Duplicate };
enum class UnknownKeys { Reject, KeepKnown };

// "BRKFEAT2" is the signed domain and format version. Header fields are LE
// generation[8], ESP GUID[16], payload size[4], reserved zero[4], request
// Unix time[8] and a NUL-padded actor ID[32]. The final 64 bytes are the
// Ed25519 signature of the header plus exact payload.
inline constexpr BrookUpdateSize kActorBytes = 32;
inline constexpr BrookUpdateSize kHeaderBytes = 80, kSignatureBytes = 64, kPayloadMax = 4096;
inline constexpr BrookUpdateSize kLocalChecksumBytes = 4;
inline constexpr BrookUpdateSize kRecordMax = kHeaderBytes + kPayloadMax + kSignatureBytes;
struct Record { const uint8_t* data; BrookUpdateSize size; };
using Verify = bool (*)(void* context, const uint8_t* message, BrookUpdateSize size, const uint8_t* signature);

namespace detail {
inline Error CheckEnvelope(Record record, const uint8_t esp[16], const char* magic,
                           BrookUpdateSize trailer, BrookUpdateSize& message) {
    const auto* data = record.data;
    if (!data || !record.size) return Error::Missing;
    if (record.size < kHeaderBytes + trailer || record.size > kHeaderBytes + kPayloadMax + trailer ||
        !BrookUpdateEqual(data, reinterpret_cast<const uint8_t*>(magic), 8) ||
        !BrookUpdateGet64(data + 8) || BrookUpdateGet32(data + 36) ||
        !BrookUpdateGet64(data + 40)) return Error::Format;
    const BrookUpdateSize payload = BrookUpdateGet32(data + 32);
    if (payload != record.size - kHeaderBytes - trailer) return Error::Format;
    if (!esp || !BrookUpdateEqual(data + 16, esp, 16)) return Error::Target;
    message = kHeaderBytes + payload;
    return Error::None;
}

inline bool ValidUnknownKey(Text key) {
    if (!key.size || key.data[0] < 'a' || key.data[0] > 'z') return false;
    for (BrookUpdateSize i = 1; i < key.size; ++i) {
        const char c = key.data[i];
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-') return false;
    }
    return true;
}

inline bool AlreadyPresent(const char* payload, const char* current, Text key) {
    // DecodeValues has already checked each preceding line's delimiters.
    for (const char* line = payload; line < current;) {
        const char* equal = line;
        while (*equal != '=') ++equal;
        if (Matches({line, BrookUpdateSize(equal - line)}, key)) return true;
        line = equal + 1;
        while (*line != '\n') ++line;
        ++line;
    }
    return false;
}

inline Error DecodeValues(Record record, BrookUpdateSize message, Origin origin, Config& result,
                          UnknownKeys unknownKeys) {
    const auto* data = record.data;
    Config parsed{};
    parsed.origin = origin;
    const auto* text = reinterpret_cast<const char*>(data);
    const char* actor = text + 48;
    BrookUpdateSize actorLength = 0;
    while (actorLength < kActorBytes && actor[actorLength]) {
        if (!ProgramChar(actor[actorLength])) return Error::Format;
        ++actorLength;
    }
    if (!actorLength || actorLength == kActorBytes) return Error::Format;
    for (BrookUpdateSize i = actorLength; i < kActorBytes; ++i)
        if (actor[i]) return Error::Format;
    parsed.actor = {actor, actorLength};
    parsed.requestedAt = BrookUpdateGet64(data + 40);
    for (BrookUpdateSize start = kHeaderBytes; start < message;) {
        BrookUpdateSize equal = start;
        while (equal < message && text[equal] != '=' && text[equal] != '\n') ++equal;
        if (equal == message || text[equal] != '=') return Error::Format;
        const Text key{text + start, equal - start};
        const BrookUpdateSize index = Lookup(key);
        if (index == kFlagCount && unknownKeys == UnknownKeys::Reject) return Error::Key;
        BrookUpdateSize end = equal + 1;
        while (end < message && text[end] != '\n') ++end;
        if (end == message) return Error::Format;
        const Text value{text + equal + 1, end - equal - 1};
        if (index == kFlagCount) {
            if (!ValidUnknownKey(key)) return Error::Key;
            for (BrookUpdateSize i = 0; i < value.size; ++i)
                if (value.data[i] < ' ' || value.data[i] > '~') return Error::Value;
            if (AlreadyPresent(text + kHeaderBytes, text + start, key)) return Error::Duplicate;
            ++parsed.unrecognized;
        } else {
            if (parsed.saved[index].data) return Error::Duplicate;
            if (!ValidateValue(kFlags[index], value)) return Error::Value;
            parsed.saved[index] = value;
        }
        start = end + 1;
    }
    parsed.generation = BrookUpdateGet64(data + 8);
    parsed.raw = data;
    parsed.bytes = record.size;
    result = parsed;
    return Error::None;
}

} // namespace detail

inline Error ParseRecord(Record record, const uint8_t esp[16], Verify verify, void* ctx, Config& result,
                         UnknownKeys unknownKeys = UnknownKeys::Reject) {
    result = {};
    BrookUpdateSize message = 0;
    const auto error = detail::CheckEnvelope(record, esp, "BRKFEAT2", kSignatureBytes, message);
    if (error != Error::None) return error;
    if (!verify || !verify(ctx, record.data, message, record.data + message)) return Error::Signature;
    return detail::DecodeValues(record, message, Origin::SignedRemote, result, unknownKeys);
}

// Only read this format from the local-only journal. The checksum detects
// interrupted writes and is never accepted as proof of remote authorization.
inline Error ParseLocalRecord(Record record, const uint8_t esp[16], Config& result,
                              UnknownKeys unknownKeys = UnknownKeys::Reject) {
    result = {};
    BrookUpdateSize message = 0;
    const auto error = detail::CheckEnvelope(record, esp, "BRKLOC01", kLocalChecksumBytes, message);
    if (error != Error::None) return error;
    if (BrookUpdateGet32(record.data + message) != BrookUpdateCrc(record.data, message))
        return Error::Checksum;
    return detail::DecodeValues(record, message, Origin::LocalDesktop, result, unknownKeys);
}

// Inputs come from the trusted desktop writer after confirmation. In
// particular, the desktop broker supplies the actor and clock, rather than
// taking them from the dialog request.
inline BrookUpdateSize EncodeLocalRecord(uint8_t* out, BrookUpdateSize capacity, const uint8_t esp[16],
                                uint64_t generation, uint64_t timestamp, Text actor, Text payload) {
    if (!out || !esp || !generation || !timestamp || !actor.data || !actor.size ||
        actor.size >= kActorBytes || (!payload.data && payload.size) || payload.size > kPayloadMax) return 0;
    const auto message = kHeaderBytes + payload.size;
    const auto total = message + kLocalChecksumBytes;
    if (capacity < total) return 0;

    for (BrookUpdateSize i = 0; i < kHeaderBytes; ++i) out[i] = 0;
    for (BrookUpdateSize i = 0; i < 8; ++i) out[i] = "BRKLOC01"[i];
    BrookUpdatePut64(out + 8, generation);
    for (BrookUpdateSize i = 0; i < 16; ++i) out[16 + i] = esp[i];
    BrookUpdatePut32(out + 32, uint32_t(payload.size));
    BrookUpdatePut64(out + 40, timestamp);
    for (BrookUpdateSize i = 0; i < actor.size; ++i) out[48 + i] = uint8_t(actor.data[i]);
    for (BrookUpdateSize i = 0; i < payload.size; ++i) out[kHeaderBytes + i] = uint8_t(payload.data[i]);
    BrookUpdatePut32(out + message, BrookUpdateCrc(out, message));

    Config validated{};
    return ParseLocalRecord({out, total}, esp, validated) == Error::None ? total : 0;
}

struct Selection {
    Config overrides;
    Error first = Error::Missing;
    Error second = Error::Missing;
    bool conflict = false;
};
inline Selection Select(Record a, Record b, const uint8_t esp[16], Verify verify, void* ctx, bool safeBoot) {
    Selection selected{};
    if (safeBoot) return selected;
    Config second{};
    selected.first = ParseRecord(a, esp, verify, ctx, selected.overrides);
    selected.second = ParseRecord(b, esp, verify, ctx, second);
    if (selected.overrides.generation == second.generation && second.generation) {
        if (selected.overrides.bytes != second.bytes ||
            !BrookUpdateEqual(selected.overrides.raw, second.raw, second.bytes)) {
            selected.overrides = {};
            selected.conflict = true;
        }
    } else if (second.generation > selected.overrides.generation) {
        selected.overrides = second;
    }
    return selected;
}

} // namespace brook::features
