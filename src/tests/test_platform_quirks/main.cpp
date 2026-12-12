// Platform quirk table (platform/quirks.h): matching on the Dell, RTX and
// QEMU identity fixtures, DMI authority, overrides and their precedence,
// /etc/quirks parsing, Settings values and the log and /proc formats.
#include "../test_platform_identity/fixtures.h"
#include "platform/quirks.h"
#include "update/feature_flags.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using namespace brook;
using namespace brook::platform;

static const QuirkEntry& Lapic() { return QuirkTable[uint32_t(Quirk::LapicTimerLostDeepCState)]; }

static void TestTableShape() {
    // Every entry carries a reason, evidence and at least one alternative; the
    // OSTP CMOS fix-up was removed from the plan (Ian, 12 Dec, answer 11).
    for (const auto& e : QuirkTable) {
        assert(e.name && e.name[0] && e.reason && e.reason[0] && e.evidence && e.evidence[0]);
        assert(e.any && e.anyCount);
        for (uint8_t i = 0; i < e.anyCount; ++i) assert(MatchKind(e.any[i]) != MatchSource::None);
        assert(!strstr(e.name, "ostp"));
        assert((e.override == QuirkOverride::Settings) == (e.settingsFlag != nullptr));
        if (e.settingsFlag) {
            // The Settings toggle is a boot feature flag: auto (follow the
            // hardware match), on, off; any platform.
            const auto index = features::Lookup({e.settingsFlag, features::Length(e.settingsFlag)});
            assert(index < features::kFlagCount);
            const auto& flag = features::kFlags[index];
            assert(flag.phase == features::Phase::Boot && flag.platform == features::Platform::Any);
            assert(flag.kind == features::Kind::Choice && !strcmp(flag.choices, "auto|on|off"));
            assert(!strcmp(flag.currentDefault, "auto") && !flag.rtxDailyDefault);
            assert(!SettingsRequest(flag.currentDefault, strlen(flag.currentDefault)).present);
        }
    }
    assert(!strcmp(Lapic().name, "lapic-timer-lost-deep-cstate"));
    assert(Lapic().override == QuirkOverride::Settings && Lapic().excludeHypervisor);
    assert(!strcmp(Lapic().aliasMarker, "/etc/cpu-idle-deep"));
}

static void TestCtrlAltDelPolicy() {
    const auto& e = QuirkTable[uint32_t(Quirk::CtrlAltDelShutdownPrompt)];
    assert(!strcmp(e.name, "ctrl-alt-del-shutdown-prompt") && e.kind == QuirkKind::Policy);
    assert(e.override == QuirkOverride::Settings && !e.aliasMarker);
    // On for the Dell (with or without SMBIOS), off for the RTX and QEMU.
    assert(QuirkMatches(e, fixtures::Dell(false)) == MatchSource::Acpi);
    assert(QuirkMatches(e, fixtures::Dell(true)) == MatchSource::Dmi);
    assert(QuirkMatches(e, fixtures::Rtx(true)) == MatchSource::None);
    assert(QuirkMatches(e, fixtures::Qemu()) == MatchSource::None);
    // Settings can turn it on for the RTX or off for the Dell.
    QuirkOverrides o{};
    o.settings = SettingsRequest("on", 2);
    assert(EvaluateQuirk(e, fixtures::Rtx(true), o).active);
    o.settings = SettingsRequest("off", 3);
    assert(!EvaluateQuirk(e, fixtures::Dell(false), o).active);
}

static void TestLapicMatch() {
    // The real Dell today: frozen loader, no SMBIOS -> ACPI.
    assert(QuirkMatches(Lapic(), fixtures::Dell(false)) == MatchSource::Acpi);
    // Main-built loader with SMBIOS -> DMI.
    assert(QuirkMatches(Lapic(), fixtures::Dell(true)) == MatchSource::Dmi);
    // No SMBIOS and OEM ids not recognised: CPU 06_3D + the exact GPU.
    auto noAcpi = fixtures::Dell(false);
    noAcpi.fadt = {};
    assert(QuirkMatches(Lapic(), noAcpi) == MatchSource::Pci);
    // ... but not on another Broadwell model with the same GPU tuple.
    noAcpi.cpu.model = 0x47;
    assert(QuirkMatches(Lapic(), noAcpi) == MatchSource::None);
    // DMI is authoritative when present: another Dell with CBX3 tables is not matched.
    auto other = fixtures::Dell(true);
    fixtures::Set(other.dmi.productName, DmiFieldBytes, "XPS 13 9350");
    assert(QuirkMatches(Lapic(), other) == MatchSource::None);
    // RTX and QEMU never match; neither does the Dell identity inside a VM.
    assert(QuirkMatches(Lapic(), fixtures::Rtx(true)) == MatchSource::None);
    assert(QuirkMatches(Lapic(), fixtures::Rtx(false)) == MatchSource::None);
    assert(QuirkMatches(Lapic(), fixtures::Qemu()) == MatchSource::None);
    auto vm = fixtures::Dell(true);
    vm.cpu.hypervisor = true;
    assert(QuirkMatches(Lapic(), vm) == MatchSource::None);
    // Nothing matches before the identity is captured.
    auto uncaptured = fixtures::Dell(true);
    uncaptured.captured = false;
    assert(QuirkMatches(Lapic(), uncaptured) == MatchSource::None);
}

static void TestEvaluate() {
    const auto dell = fixtures::Dell(false), rtx = fixtures::Rtx();
    QuirkOverrides none{};
    auto s = EvaluateQuirk(Lapic(), dell, none);
    assert(s.matched && s.active && s.matchedBy == MatchSource::Acpi && s.overriddenBy == OverrideSource::None);
    s = EvaluateQuirk(Lapic(), rtx, none);
    assert(!s.matched && !s.active);

    // /etc/quirks "-name" and the /etc/cpu-idle-deep alias clear it on the Dell.
    QuirkOverrides off{};
    off.initrd = {true, false, OverrideSource::Initrd};
    s = EvaluateQuirk(Lapic(), dell, off);
    assert(s.matched && !s.active && s.overriddenBy == OverrideSource::Initrd);
    off.initrd.source = OverrideSource::InitrdAlias;
    s = EvaluateQuirk(Lapic(), dell, off);
    assert(!s.active && s.overriddenBy == OverrideSource::InitrdAlias);
    // "+name" forces it on the RTX.
    QuirkOverrides on{};
    on.initrd = {true, true, OverrideSource::Initrd};
    s = EvaluateQuirk(Lapic(), rtx, on);
    assert(!s.matched && s.active && s.overriddenBy == OverrideSource::Initrd);

    // Settings beats the initrd for Settings quirks; QEMU fw_cfg beats both.
    QuirkOverrides both{};
    both.initrd = {true, false, OverrideSource::Initrd};
    both.settings = {true, true, OverrideSource::Settings};
    s = EvaluateQuirk(Lapic(), dell, both);
    assert(s.active && s.overriddenBy == OverrideSource::Settings);
    both.qemu = {true, false, OverrideSource::QemuFwCfg};
    s = EvaluateQuirk(Lapic(), dell, both);
    assert(!s.active && s.overriddenBy == OverrideSource::QemuFwCfg);

    // A synthetic Never entry ignores every override; a SignedInitrd entry
    // ignores Settings but honours the initrd.
    static constexpr QuirkMatch acpiDell[] = {{nullptr, nullptr, "DELL", "CBX3"}};
    QuirkEntry never{Quirk::LapicTimerLostDeepCState, "madt-test", QuirkKind::Fixup, QuirkOverride::Never,
                     acpiDell, 1, false, "test", "test", nullptr, nullptr};
    s = EvaluateQuirk(never, dell, off);
    assert(s.matched && s.active && s.overrideIgnored && s.ignoredSource == OverrideSource::InitrdAlias &&
           s.overriddenBy == OverrideSource::None);
    s = EvaluateQuirk(never, rtx, on);
    assert(!s.active && s.overrideIgnored);
    QuirkEntry signedOnly = never;
    signedOnly.override = QuirkOverride::SignedInitrd;
    QuirkOverrides settingsOnly{};
    settingsOnly.settings = {true, false, OverrideSource::Settings};
    s = EvaluateQuirk(signedOnly, dell, settingsOnly);
    assert(s.active && s.overriddenBy == OverrideSource::None && !s.overrideIgnored);
    s = EvaluateQuirk(signedOnly, dell, off);
    assert(!s.active && s.overriddenBy == OverrideSource::InitrdAlias);
    // An alternative with no fields never matches.
    static constexpr QuirkMatch empty[] = {{}};
    QuirkEntry blank = never;
    blank.any = empty;
    assert(QuirkMatches(blank, dell) == MatchSource::None);
    // A DSDT digest pins the reviewed firmware build.
    static constexpr QuirkMatch digest[] = {{nullptr, nullptr, "DELL", "CBX3", DellXps9343DsdtSha256}};
    QuirkEntry pinned = never;
    pinned.any = digest;
    assert(QuirkMatches(pinned, dell) == MatchSource::Acpi);
    auto newBios = dell;
    newBios.dsdtSha256[31] ^= 1;
    assert(QuirkMatches(pinned, newBios) == MatchSource::None);
}

static void TestParse() {
    uint32_t index = 99;
    bool enable = true;
    auto parse = [&](const char* line) {
        return ParseQuirkLine(line, strlen(line), QuirkTable, QuirkCount, index, enable);
    };
    assert(parse("") == QuirkLine::Blank && parse("  \t\r") == QuirkLine::Blank);
    assert(parse("# keep deep C-states off") == QuirkLine::Comment);
    assert(parse("-lapic-timer-lost-deep-cstate") == QuirkLine::Ok && index == 0 && !enable);
    assert(parse("  +lapic-timer-lost-deep-cstate \r") == QuirkLine::Ok && index == 0 && enable);
    assert(parse("-lapic-timer-lost-deep") == QuirkLine::Unknown);
    assert(parse("-lapic-timer-lost-deep-cstatex") == QuirkLine::Unknown);
    assert(parse("-dell-ostp-hda-mode") == QuirkLine::Unknown);
    assert(parse("lapic-timer-lost-deep-cstate") == QuirkLine::Malformed);
    assert(parse("-") == QuirkLine::Malformed);
    assert(parse("-LAPIC-timer") == QuirkLine::Malformed);
    assert(parse("-lapic timer") == QuirkLine::Malformed);

    const char text[] = "# comment\n+lapic-timer-lost-deep-cstate\nbogus\n-unknown-quirk\n-lapic-timer-lost-deep-cstate";
    QuirkRequest requests[QuirkCount]{};
    unsigned ok = 0, unknown = 0, malformed = 0, comments = 0;
    ForEachQuirkLine(text, sizeof(text) - 1, QuirkTable, QuirkCount,
                     [&](QuirkLine r, const char*, size_t, uint32_t i, bool e) {
        if (r == QuirkLine::Ok) { ++ok; requests[i] = {true, e, OverrideSource::Initrd}; }
        unknown += r == QuirkLine::Unknown;
        malformed += r == QuirkLine::Malformed;
        comments += r == QuirkLine::Comment;
    });
    assert(ok == 2 && unknown == 1 && malformed == 1 && comments == 1);
    assert(requests[0].present && !requests[0].enable); // the later line wins
}

static void TestSettings() {
    auto req = [](const char* v) { return SettingsRequest(v, v ? strlen(v) : 0); };
    auto on = req("on"), off = req("off"), autoValue = req("auto"), bad = req("onx"), absent = req(nullptr);
    assert(on.present && on.enable && on.source == OverrideSource::Settings);
    assert(off.present && !off.enable);
    assert(!autoValue.present && !bad.present && !absent.present);
    assert(!SettingsRequest("on", 1).present);
}

static void TestFormat() {
    char buf[1024];
    auto s = EvaluateQuirk(Lapic(), fixtures::Dell(false), {});
    FormatQuirkLog(Lapic(), s, buf, sizeof(buf));
    const char prefix[] = "quirk lapic-timer-lost-deep-cstate: active (matched by acpi) - CPU0 LAPIC timer";
    assert(!strncmp(buf, prefix, sizeof(prefix) - 1));
    QuirkOverrides alias{};
    alias.initrd = {true, false, OverrideSource::InitrdAlias};
    s = EvaluateQuirk(Lapic(), fixtures::Dell(true), alias);
    FormatQuirkLog(Lapic(), s, buf, sizeof(buf));
    assert(strstr(buf, ": inactive (matched by dmi), overridden off by initrd marker - "));

    QuirkState states[QuirkCount]{};
    states[0] = EvaluateQuirk(Lapic(), fixtures::Dell(false), {});
    const uint32_t n = FormatQuirks(QuirkTable, states, QuirkCount, buf, sizeof(buf));
    assert(n == strlen(buf));
    std::string text(buf);
    assert(text.rfind("name\tkind\tmatched\tactive\tmatched_by\toverride\toverridden_by\treason\n", 0) == 0);
    assert(text.find("lapic-timer-lost-deep-cstate\tpolicy\t1\t1\tacpi\tsettings\tnone\tCPU0 LAPIC") != std::string::npos);
}

int main() {
    TestTableShape();
    TestLapicMatch();
    TestCtrlAltDelPolicy();
    TestEvaluate();
    TestParse();
    TestSettings();
    TestFormat();
    puts("test_platform_quirks: ok");
}
