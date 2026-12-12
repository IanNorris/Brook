// platform/quirks.cpp -- evaluate the platform quirk table once at boot (model,
// table and override rules: quirks.h).
#include "quirks.h"
#include "../boot_features.h"
#include "../fw_cfg.h"
#include "../klog.h"
#include "serial.h"
#include "../memory/heap.h"
#include "../vfs.h"
#include "../kernel_constinit.h"

namespace brook {
namespace {

using namespace platform;

BROOK_CONSTINIT QuirkState g_states[QuirkCount]{};
bool g_applied = false;
// Active bits, written once before the scheduler starts and read lock-free.
uint64_t g_active = 0;
uint32_t g_ignoredLines = 0; // unknown or malformed override lines
static_assert(QuirkCount <= 64);

constexpr uint32_t QuirkFileMax = 4096;

// Read a small regular file from the initrd root. Returns its length, or 0
// when absent; sets tooLarge for files that do not fit.
uint32_t ReadInitrdFile(const char* path, char* out, uint32_t capacity, bool& tooLarge) {
    tooLarge = false;
    Vnode* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return 0;
    VnodeStat st{};
    uint32_t n = 0;
    if (!VfsStat(file, &st) && !st.isDir && !st.isSymlink) {
        if (st.size >= capacity) tooLarge = true;
        else if (st.size) {
            uint64_t offset = 0;
            const int got = VfsRead(file, out, uint32_t(st.size), &offset);
            n = got > 0 ? uint32_t(got) : 0;
        }
    }
    VfsRelease(file);
    return n;
}

bool FileExists(const char* path) {
    Vnode* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return false;
    VfsRelease(file);
    return true;
}

void ApplyLines(const char* text, uint32_t n, const char* origin, OverrideSource source, QuirkRequest* requests) {
    ForEachQuirkLine(text, n, QuirkTable, QuirkCount,
                     [&](QuirkLine r, const char* line, size_t length, uint32_t index, bool enable) {
        char shown[64];
        const size_t m = length < sizeof(shown) - 1 ? length : sizeof(shown) - 1;
        for (size_t i = 0; i < m; ++i) shown[i] = (line[i] >= 0x20 && line[i] < 0x7f) ? line[i] : '?';
        shown[m] = 0;
        if (r == QuirkLine::Unknown) SerialPrintf("quirks: %s: unknown quirk '%s' ignored\n", origin, shown);
        else if (r == QuirkLine::Malformed) SerialPrintf("quirks: %s: malformed line '%s' ignored\n", origin, shown);
        if (r == QuirkLine::Unknown || r == QuirkLine::Malformed) ++g_ignoredLines;
        else if (r == QuirkLine::Ok) requests[index] = {true, enable, source};
    });
}

void LogQuirks(bool file) {
    for (uint32_t i = 0; i < QuirkCount; ++i) {
        const auto& e = QuirkTable[i];
        const auto& s = g_states[i];
        if (!s.matched && s.overriddenBy == OverrideSource::None && !s.overrideIgnored) continue;
        char line[256];
        FormatQuirkLog(e, s, line, sizeof(line));
        if (file) KLog("%s", line);
        else SerialPrintf("%s\n", line);
        if (s.overriddenBy == OverrideSource::InitrdAlias) {
            if (file) KLog("quirk %s: %s present (alias for -%s)", e.name, e.aliasMarker, e.name);
            else SerialPrintf("quirk %s: %s present (alias for -%s)\n", e.name, e.aliasMarker, e.name);
        }
    }
}

} // namespace

namespace platform {
bool QuirkActive(Quirk q) {
    const uint32_t i = uint32_t(q);
    return i < QuirkCount && (__atomic_load_n(&g_active, __ATOMIC_ACQUIRE) >> i & 1);
}
const QuirkState& QuirkStateOf(Quirk q) {
    const uint32_t i = uint32_t(q) < QuirkCount ? uint32_t(q) : 0;
    return g_states[i];
}
bool QuirksApplied() { return __atomic_load_n(&g_applied, __ATOMIC_ACQUIRE); }
} // namespace platform

void QuirksApply() {
    if (QuirksApplied()) return;
    const auto& id = Identity();
    QuirkRequest initrd[QuirkCount]{};
    QuirkRequest qemu[QuirkCount]{};

    // 1. /etc/quirks in the signed initrd (the root is the initrd here).
    if (auto* text = static_cast<char*>(kmalloc(QuirkFileMax))) {
        bool tooLarge = false;
        const uint32_t n = ReadInitrdFile("/etc/quirks", text, QuirkFileMax, tooLarge);
        if (tooLarge) {
            SerialPrintf("quirks: /etc/quirks larger than %u bytes ignored\n", QuirkFileMax);
            ++g_ignoredLines;
        }
        else if (n) ApplyLines(text, n, "/etc/quirks", OverrideSource::Initrd, initrd);
        // 3. QEMU tests only: fw_cfg does not exist on hardware, and the entry
        // is refused unless CPUID reports a hypervisor.
        if (id.cpu.hypervisor) {
            const uint32_t q = FwCfgReadFile("opt/brook/quirks", text, QuirkFileMax - 1);
            if (q) ApplyLines(text, q, "fw_cfg opt/brook/quirks", OverrideSource::QemuFwCfg, qemu);
        }
        kfree(text);
    }

    uint64_t active = 0;
    for (uint32_t i = 0; i < QuirkCount; ++i) {
        const auto& e = QuirkTable[i];
        QuirkOverrides o{};
        o.initrd = initrd[i];
        // Marker aliases (e.g. /etc/cpu-idle-deep) mean "-name" unless
        // /etc/quirks says something about this quirk.
        if (!o.initrd.present && e.aliasMarker && FileExists(e.aliasMarker))
            o.initrd = {true, false, OverrideSource::InitrdAlias};
        // 2. Settings: the signed feature journal (falls back to the image
        // default in F8 safe mode).
        if (e.override == QuirkOverride::Settings && e.settingsFlag) {
            const auto value = BootFeatureOverride(e.settingsFlag);
            o.settings = SettingsRequest(value.data, value.size);
            if (value.data) BootFeatureApplied(e.settingsFlag);
        }
        o.qemu = qemu[i];
        g_states[i] = EvaluateQuirk(e, id, o);
        const auto& s = g_states[i];
        if (s.active) active |= uint64_t(1) << i;
    }
    // Runs before KLogInit(): serial now, BROOK.LOG from QuirksLogBoot().
    LogQuirks(false);
    __atomic_store_n(&g_active, active, __ATOMIC_RELEASE);
    __atomic_store_n(&g_applied, true, __ATOMIC_RELEASE);
}

void QuirksLogBoot() {
    char line[256];
    FormatIdentitySummary(Identity(), line, sizeof(line));
    KLog("%s", line);
    if (g_ignoredLines) KLog("quirks: %u override lines ignored (see serial log)", g_ignoredLines);
    LogQuirks(true);
}

uint32_t QuirksFormat(char* out, uint32_t capacity) {
    return FormatQuirks(QuirkTable, g_states, QuirkCount, out, capacity);
}

} // namespace brook
