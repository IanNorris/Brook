// Synthetic /sys CPU lists and /proc cgroup text; Linux formats are the spec.
#include "../../kernel/src/synthetic_system_files.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
unsigned failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "SYNTHETIC FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)
bool Is(const char* got, const char* want) { return got && !std::strcmp(got, want); }
}

int main()
{
    using brook::SysfsCpuAttribute;
    static_assert(brook::g_sysfsCpuLists.text[4][0] == '0' && brook::g_sysfsCpuLists.text[4][2] == '3');
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/possible", 4, 64), "0-3\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/present", 4, 64), "0-3\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 4, 64), "0-3\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 1, 64), "0\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 0, 64), "0\n")); // before SMP
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 2, 64), "0-1\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 11, 64), "0-10\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 64, 64), "0-63\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/online", 200, 64), "0-63\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/offline", 4, 64), "\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/kernel_max", 4, 64), "63\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/kernel_max", 4, 8), "7\n"));
    CHECK(Is(SysfsCpuAttribute("/sys/devices/system/cpu/kernel_max", 4, 1), "0\n"));
    for (const char* other : {"/sys/devices/system/cpu/possible/", "/sys/devices/system/cpu/possiblex",
                              "/sys/devices/system/cpu/cpu0", "/sys/devices/system/cpu", "/sys/devices/system/CPU/online",
                              "/proc/self/cgroup", "", "/sys/devices/system/cpu/"})
        CHECK(!SysfsCpuAttribute(other, 4, 64));
    CHECK(!SysfsCpuAttribute(nullptr, 4, 64));
    CHECK(!std::strcmp(brook::ProcCgroupText, "0::/\n"));
    using brook::SyntheticProbeFile;
    using brook::SyntheticTraceMarkerPath;
    for (const char* trace : {"/sys/kernel/tracing/trace_marker", "/sys/kernel/debug/tracing/trace_marker",
                              "/sys/kernel/tracing/trace_marker_raw", "/sys/kernel/debug/tracing/trace_marker_raw"})
        CHECK(SyntheticTraceMarkerPath(trace));
    for (const char* other : {"/sys/kernel/tracing/trace", "/sys/kernel/tracing/trace_marker/", "/sys/kernel/tracing",
                              "/sys/kernel/tracing/trace_markers", "", "/trace_marker"})
        CHECK(!SyntheticTraceMarkerPath(other));
    CHECK(!SyntheticTraceMarkerPath(nullptr));
    // Never the TSC until the reported frequency is real (see the header comment).
    CHECK(Is(SyntheticProbeFile("/sys/devices/system/clocksource/clocksource0/current_clocksource"), "jiffies\n"));
    CHECK(Is(SyntheticProbeFile("/sys/devices/system/clocksource/clocksource0/available_clocksource"), "jiffies\n"));
    // PSI lines follow the kernel's exact "some avg10=%lu.%02lu ... total=%llu" format.
    for (const char* psi : {"/proc/pressure/cpu", "/proc/pressure/io", "/proc/pressure/memory"}) {
        const char* text = SyntheticProbeFile(psi);
        CHECK(text && !std::strncmp(text, "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n", 47));
        CHECK(text && std::strstr(text, "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"));
    }
    CHECK(Is(SyntheticProbeFile("/proc/sys/vm/overcommit_memory"), "0\n"));
    for (const char* other : {"/proc/pressure", "/proc/pressure/", "/proc/pressure/irq", "/proc/sys/vm/overcommit_memory/",
                              "/proc/sys/vm/overcommit_ratio", "/sys/devices/system/clocksource/clocksource0",
                              "/sys/devices/system/clocksource/clocksource0/current_clocksourcex", ""})
        CHECK(!SyntheticProbeFile(other));
    CHECK(!SyntheticProbeFile(nullptr));
    std::printf("synthetic system files: %u failures\n", failures);
    return failures ? 1 : 0;
}
