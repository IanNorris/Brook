#pragma once
// platform/quirks.h -- the runtime platform quirk table (PLAN quirks-12dec
// 2.3-2.5). A quirk is one reviewed hardware or firmware erratum: a match on
// the platform identity (identity.h), a reason, an evidence pointer and an
// override policy. Code asks QuirkActive(Quirk::X) instead of testing a
// compile-time machine macro.
//
// Matching: an entry lists alternative matches (any one suffices); every field
// an alternative sets must match. When the entry has a DMI alternative and the
// boot has DMI, DMI is authoritative and the ACPI/PCI/CPU alternatives are not
// consulted (they are fallbacks for loaders that pass no SMBIOS, such as the
// frozen generic Dell loader). excludeHypervisor never matches inside a VM.
//
// Overrides, strongest last:
//   1. /etc/quirks in the signed initrd: lines "+name", "-name", "# comment";
//      per-quirk marker aliases (e.g. /etc/cpu-idle-deep) act as "-name" when
//      /etc/quirks has no line for that quirk. Never read from /data.
//   2. Settings (QuirkOverride::Settings only): the signed feature-flag
//      journal value of the quirk's flag, "on" or "off" ("auto": no override).
//   3. QEMU tests: fw_cfg opt/brook/quirks, honoured only under a hypervisor.
// QuirkOverride::Never entries ignore every override (logged).
//
// Pure: host-tested in src/tests/test_platform_quirks. The kernel state lives
// in quirks.cpp.
#include <stddef.h>
#include <stdint.h>
#include "identity.h"

namespace brook::platform {

enum class Quirk : uint16_t {
    LapicTimerLostDeepCState,
    CtrlAltDelShutdownPrompt,
    Count,
};
constexpr uint32_t QuirkCount = uint32_t(Quirk::Count);

enum class QuirkKind : uint8_t { Policy, Fixup };
// Who may override the hardware match: nobody, the signed initrd only, or the
// signed initrd and Settings (non-security quirks only; Ian, 12 Dec).
enum class QuirkOverride : uint8_t { Never, SignedInitrd, Settings };
enum class OverrideSource : uint8_t { None, Initrd, InitrdAlias, Settings, QemuFwCfg };

inline const char* QuirkKindName(QuirkKind k) { return k == QuirkKind::Fixup ? "fixup" : "policy"; }
inline const char* QuirkOverrideName(QuirkOverride o) {
    return o == QuirkOverride::Never ? "never" : o == QuirkOverride::Settings ? "settings" : "signed-initrd";
}
inline const char* OverrideSourceName(OverrideSource s) {
    switch (s) {
    case OverrideSource::None: return "none";
    case OverrideSource::Initrd: return "/etc/quirks";
    case OverrideSource::InitrdAlias: return "initrd marker";
    case OverrideSource::Settings: return "settings";
    case OverrideSource::QemuFwCfg: return "fw_cfg opt/brook/quirks";
    }
    return "invalid";
}

struct QuirkMatch {
    // DMI (requires SMBIOS).
    const char* dmiVendor = nullptr;
    const char* dmiProduct = nullptr;
    // ACPI: OEM id and table id of both the DSDT and the FADT; optional DSDT digest.
    const char* acpiOem = nullptr;
    const char* acpiTable = nullptr;
    const uint8_t* dsdtSha256 = nullptr;
    // PCI: a device with this vendor:device (sub ids when nonzero; revision when >= 0).
    uint16_t pciVendor = 0, pciDevice = 0, pciSubVendor = 0, pciSubDevice = 0;
    int16_t pciRevision = -1;
    // CPU: vendor string and display family/model range (family 0: any).
    const char* cpuVendor = nullptr;
    uint16_t cpuFamily = 0;
    uint8_t cpuModelMin = 0, cpuModelMax = 0xff;
};

struct QuirkEntry {
    Quirk id;
    const char* name;
    QuirkKind kind;
    QuirkOverride override;
    const QuirkMatch* any;
    uint8_t anyCount;
    bool excludeHypervisor;
    const char* reason;        // one line, shown in the log and /proc
    const char* evidence;      // journal or decision reference
    const char* aliasMarker;   // initrd file whose presence means "-name" (or null)
    const char* settingsFlag;  // feature flag for QuirkOverride::Settings (or null)
};

struct QuirkRequest {
    bool present = false;
    bool enable = false;
    OverrideSource source = OverrideSource::None;
};

struct QuirkState {
    bool matched = false;
    bool active = false;
    MatchSource matchedBy = MatchSource::None;
    OverrideSource overriddenBy = OverrideSource::None;
    bool overrideIgnored = false;   // an override was requested but the entry is Never
    OverrideSource ignoredSource = OverrideSource::None;
};

// ---- the table ------------------------------------------------------------

inline constexpr uint8_t DellXps9343DsdtSha256[32] = {
    0xc2,0xe4,0x4a,0x08,0xeb,0x6f,0xc9,0xd8,0x82,0x29,0xac,0x91,0xf5,0x11,0x6a,0xce,
    0x13,0x38,0x09,0xfe,0xf3,0xe9,0x09,0x0f,0x47,0x87,0xfa,0x1c,0xc1,0xac,0xa5,0x6f,
};

namespace quirk_table {
// Dell XPS 13 9343 (Broadwell-U): DMI, else its ACPI OEM ids, else a 06_3D CPU
// with the board's exact GPU (8086:1616 rev 9, 1028:0665).
inline constexpr QuirkMatch LapicTimerMatches[] = {
    {"Dell Inc.", "XPS 13 9343"},
    {nullptr, nullptr, "DELL", "CBX3"},
    {nullptr, nullptr, nullptr, nullptr, nullptr, 0x8086, 0x1616, 0x1028, 0x0665, 9, "GenuineIntel", 6, 0x3d, 0x3d},
};
// Policy, not an erratum: the machines whose keyboard path offers the checked
// Ctrl+Alt+Del shutdown prompt (Ian, 12 Dec answer 1: the Dell only). Same
// identity as the Dell above; QEMU never matches (force it with fw_cfg).
inline constexpr QuirkMatch CtrlAltDelPromptMatches[] = {
    {"Dell Inc.", "XPS 13 9343"},
    {nullptr, nullptr, "DELL", "CBX3"},
};
} // namespace quirk_table

inline constexpr QuirkEntry QuirkTable[] = {
    {Quirk::LapicTimerLostDeepCState, "lapic-timer-lost-deep-cstate", QuirkKind::Policy, QuirkOverride::Settings,
     quirk_table::LapicTimerMatches, 3, true,
     "CPU0 LAPIC timer interrupt lost in MWAIT C3/C6 (1.4 s stalls) despite ARAT; idle default HLT",
     "journal 9 Dec stall-watch, gen 396 A/B; Dell generic line cpu_idle.cpp",
     "/etc/cpu-idle-deep", "quirk-lapic-timer-lost-deep-cstate"},
    {Quirk::CtrlAltDelShutdownPrompt, "ctrl-alt-del-shutdown-prompt", QuirkKind::Policy, QuirkOverride::Settings,
     quirk_table::CtrlAltDelPromptMatches, 2, true,
     "Ctrl+Alt+Del opens the checked shutdown prompt on the local desktop",
     "PLAN quirks-12dec answer 1 (Dell only); was #if BROOK_GENERIC_INSTALL in compositor.cpp",
     nullptr, "quirk-ctrl-alt-del-shutdown-prompt"},
};
static_assert(sizeof(QuirkTable) / sizeof(QuirkTable[0]) == QuirkCount, "one table entry per Quirk");

constexpr bool QuirkTableOrdered() {
    for (uint32_t i = 0; i < QuirkCount; ++i)
        if (uint32_t(QuirkTable[i].id) != i) return false;
    return true;
}
static_assert(QuirkTableOrdered(), "QuirkTable is indexed by Quirk");

// ---- matching -------------------------------------------------------------

inline bool MatchHasDmi(const QuirkMatch& m) { return m.dmiVendor || m.dmiProduct; }
inline MatchSource MatchKind(const QuirkMatch& m) {
    if (MatchHasDmi(m)) return MatchSource::Dmi;
    if (m.acpiOem || m.acpiTable || m.dsdtSha256) return MatchSource::Acpi;
    if (m.pciVendor || m.pciDevice) return MatchSource::Pci;
    if (m.cpuVendor || m.cpuFamily) return MatchSource::Cpu;
    return MatchSource::None;
}

inline bool MatchOne(const QuirkMatch& m, const PlatformIdentity& id) {
    if (MatchKind(m) == MatchSource::None) return false; // an empty alternative never matches
    if (MatchHasDmi(m)) {
        if (!id.dmi.valid || !DmiFieldIs(id.dmi.sysVendor, m.dmiVendor) || !DmiFieldIs(id.dmi.productName, m.dmiProduct))
            return false;
    }
    if (m.acpiOem || m.acpiTable) {
        if (!AcpiOemIs(id.dsdt, m.acpiOem ? m.acpiOem : "", m.acpiTable) ||
            !AcpiOemIs(id.fadt, m.acpiOem ? m.acpiOem : "", m.acpiTable))
            return false;
    }
    if (m.dsdtSha256) {
        if (!id.dsdtHashed) return false;
        for (int i = 0; i < 32; ++i) if (id.dsdtSha256[i] != m.dsdtSha256[i]) return false;
    }
    if (m.pciVendor || m.pciDevice) {
        bool found = false;
        for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax && !found; ++i) {
            const auto& p = id.pci[i];
            found = p.vendor == m.pciVendor && p.device == m.pciDevice &&
                    (!m.pciSubVendor || p.subVendor == m.pciSubVendor) &&
                    (!m.pciSubDevice || p.subDevice == m.pciSubDevice) &&
                    (m.pciRevision < 0 || p.revision == uint8_t(m.pciRevision));
        }
        if (!found) return false;
    }
    if (m.cpuVendor && !identity_detail::StrEq(id.cpu.vendor, m.cpuVendor)) return false;
    if (m.cpuFamily && (id.cpu.family != m.cpuFamily || id.cpu.model < m.cpuModelMin || id.cpu.model > m.cpuModelMax))
        return false;
    return true;
}

// The hardware match alone, before overrides.
inline MatchSource QuirkMatches(const QuirkEntry& e, const PlatformIdentity& id) {
    if (!id.captured) return MatchSource::None;
    if (e.excludeHypervisor && id.cpu.hypervisor) return MatchSource::None;
    bool dmiAlternative = false;
    for (uint8_t i = 0; i < e.anyCount; ++i) dmiAlternative |= MatchHasDmi(e.any[i]);
    const bool dmiOnly = dmiAlternative && id.dmi.valid;
    for (uint8_t i = 0; i < e.anyCount; ++i) {
        const auto& m = e.any[i];
        if (dmiOnly && !MatchHasDmi(m)) continue;
        if (MatchOne(m, id)) return MatchKind(m);
    }
    return MatchSource::None;
}

// Override sources in increasing strength (see the header comment).
struct QuirkOverrides {
    QuirkRequest initrd;    // /etc/quirks line, or the alias marker
    QuirkRequest settings;  // feature flag "on"/"off"
    QuirkRequest qemu;      // fw_cfg (already filtered to hypervisor boots)
};

inline QuirkState EvaluateQuirk(const QuirkEntry& e, const PlatformIdentity& id, const QuirkOverrides& o) {
    QuirkState s{};
    s.matchedBy = QuirkMatches(e, id);
    s.matched = s.matchedBy != MatchSource::None;
    s.active = s.matched;
    const QuirkRequest* chosen = nullptr;
    if (o.initrd.present) chosen = &o.initrd;
    if (o.settings.present && e.override == QuirkOverride::Settings) chosen = &o.settings;
    if (o.qemu.present) chosen = &o.qemu;
    if (!chosen) return s;
    if (e.override == QuirkOverride::Never) {
        s.overrideIgnored = true;
        s.ignoredSource = chosen->source;
        return s;
    }
    s.active = chosen->enable;
    s.overriddenBy = chosen->source;
    return s;
}

// ---- /etc/quirks parsing --------------------------------------------------

enum class QuirkLine : uint8_t { Blank, Comment, Ok, Unknown, Malformed };

// One line (no newline). On Ok, index is the table index and enable the sign.
// Surrounding blanks and a trailing '\r' are ignored.
inline QuirkLine ParseQuirkLine(const char* line, size_t length, const QuirkEntry* table, uint32_t count,
                                uint32_t& index, bool& enable) {
    while (length && (line[0] == ' ' || line[0] == '\t')) { ++line; --length; }
    while (length && (line[length - 1] == ' ' || line[length - 1] == '\t' || line[length - 1] == '\r')) --length;
    if (!length) return QuirkLine::Blank;
    if (line[0] == '#') return QuirkLine::Comment;
    if ((line[0] != '+' && line[0] != '-') || length < 2) return QuirkLine::Malformed;
    enable = line[0] == '+';
    const char* name = line + 1;
    const size_t n = length - 1;
    for (size_t i = 0; i < n; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return QuirkLine::Malformed;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const char* t = table[i].name;
        size_t k = 0;
        while (k < n && t[k] && t[k] == name[k]) ++k;
        if (k == n && !t[k]) { index = i; return QuirkLine::Ok; }
    }
    return QuirkLine::Unknown;
}

// Visit every line of a /etc/quirks text; the callback gets the parse result,
// the line and (on Ok) the index and sign. Later lines for a quirk win.
template<class Fn>
inline void ForEachQuirkLine(const char* text, size_t length, const QuirkEntry* table, uint32_t count, Fn&& fn) {
    size_t at = 0;
    while (at < length) {
        size_t end = at;
        while (end < length && text[end] != '\n') ++end;
        uint32_t index = 0;
        bool enable = false;
        const QuirkLine r = ParseQuirkLine(text + at, end - at, table, count, index, enable);
        fn(r, text + at, end - at, index, enable);
        at = end + 1;
    }
}

// Feature-flag value for a Settings quirk: "on" forces, "off" clears, anything
// else (including "auto" and empty) leaves the hardware match.
inline QuirkRequest SettingsRequest(const char* value, size_t length) {
    auto is = [&](const char* s) {
        size_t i = 0;
        while (i < length && s[i] && value[i] == s[i]) ++i;
        return i == length && !s[i];
    };
    if (!value || !length) return {};
    if (is("on")) return {true, true, OverrideSource::Settings};
    if (is("off")) return {true, false, OverrideSource::Settings};
    return {};
}

// ---- formatting -----------------------------------------------------------

// One log line per matched or overridden quirk, e.g.
// quirk lapic-timer-lost-deep-cstate: active (matched by acpi) - CPU0 LAPIC ...
inline uint32_t FormatQuirkLog(const QuirkEntry& e, const QuirkState& s, char* out, uint32_t capacity) {
    TextOut t{out, capacity};
    if (out && capacity) out[0] = 0;
    t.str("quirk "); t.str(e.name); t.str(": ");
    t.str(s.active ? "active" : "inactive");
    if (s.matched) { t.str(" (matched by "); t.str(MatchSourceName(s.matchedBy)); t.put(')'); }
    else t.str(" (not matched)");
    if (s.overriddenBy != OverrideSource::None) {
        t.str(", overridden "); t.str(s.active ? "on" : "off"); t.str(" by "); t.str(OverrideSourceName(s.overriddenBy));
    }
    if (s.overrideIgnored) { t.str(", override from "); t.str(OverrideSourceName(s.ignoredSource)); t.str(" ignored (never)"); }
    t.str(" - "); t.str(e.reason);
    return t.size;
}

// /proc/brook_quirks: a header and one row per table entry.
inline uint32_t FormatQuirks(const QuirkEntry* table, const QuirkState* states, uint32_t count, char* out,
                             uint32_t capacity) {
    TextOut t{out, capacity};
    if (out && capacity) out[0] = 0;
    t.str("name\tkind\tmatched\tactive\tmatched_by\toverride\toverridden_by\treason\n");
    for (uint32_t i = 0; i < count; ++i) {
        const auto& e = table[i];
        const auto& s = states[i];
        t.str(e.name); t.put('\t'); t.str(QuirkKindName(e.kind)); t.put('\t');
        t.dec(s.matched); t.put('\t'); t.dec(s.active); t.put('\t');
        t.str(MatchSourceName(s.matchedBy)); t.put('\t'); t.str(QuirkOverrideName(e.override)); t.put('\t');
        t.str(s.overrideIgnored ? "ignored" : OverrideSourceName(s.overriddenBy)); t.put('\t');
        t.str(e.reason); t.put('\n');
    }
    return t.size;
}

// Kernel state (quirks.cpp). QuirkActive is a lock-free read, valid after
// QuirksApply(); before it every quirk reads inactive. Host tests that
// compile kernel callers define their own.
bool QuirkActive(Quirk q);
#if !defined(BROOK_HOST_TEST)
const QuirkState& QuirkStateOf(Quirk q);
bool QuirksApplied();
#endif

} // namespace brook::platform

namespace brook {
// Evaluate the table once (after PlatformIdentityCapture and with the initrd
// mounted, before the scheduler starts) and log one line per matched or
// overridden quirk.
void QuirksApply();
// Repeat the identity summary and quirk lines into BROOK.LOG once KLogInit()
// has opened it (QuirksApply runs earlier and logs to serial).
void QuirksLogBoot();
// /proc/brook_quirks text and the bridge reply source.
uint32_t QuirksFormat(char* out, uint32_t capacity);
} // namespace brook
