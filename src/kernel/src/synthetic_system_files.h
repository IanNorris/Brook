#pragma once
// synthetic_system_files.h -- fixed-format /sys and /proc text Brook
// synthesizes for Linux software. Pure and host-testable.
#include <stdint.h>

namespace brook {

// Linux cpulist text ("0\n", "0-3\n") for CPUs [0,count). Brook brings CPUs
// up as a dense prefix and has no hotplug, so possible == present == online.
struct SysfsCpuLists {
    char text[65][8];
    constexpr SysfsCpuLists() : text{} {
        for (uint32_t count = 1; count <= 64; ++count) {
            char* out = text[count];
            uint32_t at = 0;
            out[at++] = '0';
            if (count > 1) {
                const uint32_t last = count - 1;
                out[at++] = '-';
                if (last >= 10) out[at++] = char('0' + last / 10);
                out[at++] = char('0' + last % 10);
            }
            out[at++] = '\n';
            out[at] = 0;
        }
        text[0][0] = '\n'; // an empty list (e.g. "offline")
    }
};
inline constexpr SysfsCpuLists g_sysfsCpuLists{};

inline bool SyntheticPathEqual(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// Content for /sys/devices/system/cpu/{possible,present,online,offline,
// kernel_max}, or nullptr. maxCpus is the kernel's CPU limit (NR_CPUS).
inline const char* SysfsCpuAttribute(const char* path, uint32_t online, uint32_t maxCpus)
{
    static constexpr char prefix[] = "/sys/devices/system/cpu/";
    if (!path) return nullptr;
    uint32_t i = 0;
    for (; prefix[i]; ++i) if (path[i] != prefix[i]) return nullptr;
    const char* leaf = path + i;
    if (online < 1) online = 1;
    if (online > 64) online = 64;
    if (SyntheticPathEqual(leaf, "possible") || SyntheticPathEqual(leaf, "present") ||
        SyntheticPathEqual(leaf, "online"))
        return g_sysfsCpuLists.text[online];
    if (SyntheticPathEqual(leaf, "offline")) return g_sysfsCpuLists.text[0];
    if (SyntheticPathEqual(leaf, "kernel_max")) {
        // kernel_max is NR_CPUS-1 printed as a number; reuse the list's tail.
        if (maxCpus < 2 || maxCpus > 64) return "0\n";
        return g_sysfsCpuLists.text[maxCpus] + 2; // "0-63\n" -> "63\n"
    }
    return nullptr;
}

// /proc/<pid>/cgroup: every task is in the cgroup v2 root. Brook has no
// cgroup hierarchy, so consumers (libuv, Rust std, Firefox) find no limits.
inline constexpr char ProcCgroupText[] = "0::/\n";

// Probe files Steam, Wine and Fossilize look for on every start. Each is a file
// real Linux has, so a missing one only costs wasted syscalls and log noise.

// Write-and-discard tracing files. Linux's trace_marker accepts writes and
// feeds the tracing ring; Brook has no tracer, so the writes are dropped.
inline bool SyntheticTraceMarkerPath(const char* path)
{
    if (!path) return false;
    return SyntheticPathEqual(path, "/sys/kernel/tracing/trace_marker") ||
           SyntheticPathEqual(path, "/sys/kernel/tracing/trace_marker_raw") ||
           SyntheticPathEqual(path, "/sys/kernel/debug/tracing/trace_marker") ||
           SyntheticPathEqual(path, "/sys/kernel/debug/tracing/trace_marker_raw");
}

// The clocksource Brook reports. Brook's elapsed clock is the calibrated TSC,
// but /proc/cpuinfo reports a fixed "cpu MHz", and a program told "tsc" may read
// the counter directly and scale it by a frequency taken from there (Wine's QPC
// does this). Until the reported frequency is real, name the generic fallback
// source so such programs keep to clock_gettime. Flip to "tsc" together with an
// accurate cpuinfo/cpufreq frequency.
inline constexpr char SysfsCurrentClocksource[] = "jiffies\n";

// Read-only text files: the clocksource pair, PSI (all-zero, since Brook keeps
// no stall accounting and "no pressure" is the safe answer) and the memory
// overcommit mode (heuristic, the Linux default). nullptr when not one of them.
inline const char* SyntheticProbeFile(const char* path)
{
    if (!path) return nullptr;
    if (SyntheticPathEqual(path, "/sys/devices/system/clocksource/clocksource0/current_clocksource"))
        return SysfsCurrentClocksource;
    if (SyntheticPathEqual(path, "/sys/devices/system/clocksource/clocksource0/available_clocksource"))
        return SysfsCurrentClocksource;
    // cpu has no "full" line before Linux 5.13; later kernels print both, zeroed.
    if (SyntheticPathEqual(path, "/proc/pressure/cpu"))
        return "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
               "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    if (SyntheticPathEqual(path, "/proc/pressure/io") || SyntheticPathEqual(path, "/proc/pressure/memory"))
        return "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
               "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    if (SyntheticPathEqual(path, "/proc/sys/vm/overcommit_memory")) return "0\n";
    return nullptr;
}

} // namespace brook
