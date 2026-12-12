#include "stall_watch.h"
#include "boot_features.h"
#include "hard_lockup.h"
#include "smp.h"
#include "process.h"
#include "scheduler.h"
#include "tsc_clock.h"
#include "apic.h"
#include "kprintf.h"
#include "lock_watch.h"
#include "vfs.h"
#include "cpu_idle.h"
#ifdef BROOK_REGISTER_TEST_HOOKS
#include "spinlock.h"
#include "sync/kmutex.h"
#endif

namespace brook {
namespace {
struct alignas(64) CpuStamp { uint64_t ns; uint64_t rip; uint32_t pid; uint32_t ticks; uint32_t sequence; char name[16]; };
// Longest interval between two timer ticks on each CPU since the last dump,
// with the code that was running before and after it. A gap on every CPU at
// once points to firmware (SMM); a gap on one CPU to interrupts held off there.
struct alignas(64) CpuGap { uint64_t ns; uint64_t endNs; uint64_t beforeRip; uint64_t afterRip; uint32_t beforePid; uint32_t afterPid; };
CpuGap g_gap[MAX_CPUS];
// The most recent gap of 100 ms or more on each CPU (the longest one above
// is kept since the last dump, so an older, longer boot-time gap would hide
// the one that matters at a later stall).
CpuGap g_recentGap[MAX_CPUS];
uint32_t g_recentGaps[MAX_CPUS];
// The watcher's CPU before its sleep and after it woke.
uint32_t g_watcherCpuBefore = ~0u, g_watcherCpuAfter = ~0u;
CpuStamp g_stamp[MAX_CPUS];
const char* volatile g_trigger = nullptr;
uint64_t g_lastDumpNs = 0;
uint32_t g_dumps = 0;
int g_lockWatchImage = -1;

uint64_t NowNs() { return TscClockAvailable() ? TscClockReadNs() : ApicTickCount() * 1000000ull; }

void Dump(const char* why, uint64_t late_ms) {
    const uint64_t now = NowNs();
    if (g_lastDumpNs && now - g_lastDumpNs < 5000000000ull) return;
    g_lastDumpNs = now; ++g_dumps;
    // Freeze the evidence before logging. KPrintf itself takes locks and
    // can run long enough for timer IRQs to replace the sample on other CPUs.
    struct Sample { uint64_t ns, rip; uint32_t pid, ticks; char name[16]; } snapshot[MAX_CPUS]{};
    for (uint32_t c = 0; c < MAX_CPUS; ++c) {
        const auto& stamp = g_stamp[c];
        for (unsigned retry = 0; retry < 3; ++retry) {
            const uint32_t sequence = __atomic_load_n(&stamp.sequence, __ATOMIC_ACQUIRE);
            if (sequence & 1) continue;
            const Sample value{__atomic_load_n(&stamp.ns,__ATOMIC_RELAXED),
                               __atomic_load_n(&stamp.rip,__ATOMIC_RELAXED),
                               __atomic_load_n(&stamp.pid,__ATOMIC_RELAXED),
                               __atomic_load_n(&stamp.ticks,__ATOMIC_RELAXED), {}};
            char name[16];
            for (unsigned i = 0; i < sizeof(name); ++i) name[i] = __atomic_load_n(&stamp.name[i], __ATOMIC_RELAXED);
            if (__atomic_load_n(&stamp.sequence,__ATOMIC_ACQUIRE) != sequence) continue;
            snapshot[c] = value;
            for (unsigned i = 0; i < sizeof(name); ++i) snapshot[c].name[i] = name[i];
            snapshot[c].name[sizeof(name) - 1] = 0;
            break;
        }
    }
    KPrintf("stall-watch #%u: %s (watcher late %lu ms) at %lu ms, watcher cpu %d->%d\n", g_dumps, why,
            (unsigned long)late_ms, (unsigned long)(now / 1000000), int(g_watcherCpuBefore), int(g_watcherCpuAfter));
    for (uint32_t c = 0; c < MAX_CPUS; ++c) {
        const auto& stamp = snapshot[c];
        const uint64_t ns = stamp.ns;
        if (!ns) continue;
        // stamps come from other CPUs' clocks: a stamp slightly ahead of `now` is age 0, not huge
        const int64_t age = int64_t(now - ns);
        KPrintf("stall-watch   cpu %u: last tick %ld ms ago, rip %lx, pid %u (%s), ticks %u\n", c,
                (long)(age > 0 ? age / 1000000 : 0), (unsigned long)stamp.rip, stamp.pid,
                stamp.name[0] ? stamp.name : "idle", stamp.ticks);
        const CpuGap recent = g_recentGap[c];
        if (recent.ns)
            KPrintf("stall-watch   cpu %u: latest tick gap >=100 ms: %lu ms ending %ld ms ago (%u such gaps), "
                    "before rip %lx pid %u, after rip %lx pid %u\n", c, (unsigned long)(recent.ns / 1000000),
                    (long)(now > recent.endNs ? (now - recent.endNs) / 1000000 : 0), g_recentGaps[c],
                    (unsigned long)recent.beforeRip, recent.beforePid, (unsigned long)recent.afterRip, recent.afterPid);
        CpuIdleLongIdle idle{};
        if (CpuIdleReadLongIdle(c, idle))
            KPrintf("stall-watch   cpu %u: %lu idle residencies >=100 ms; latest %lu ms in %s ending %ld ms ago\n",
                    c, (unsigned long)idle.count, (unsigned long)(idle.us / 1000), CpuIdleStateName(idle.state),
                    (long)(idle.endNs && now > idle.endNs ? (now - idle.endNs) / 1000000 : 0));
        const CpuGap gap = g_gap[c];
        __atomic_store_n(&g_gap[c].ns, 0ull, __ATOMIC_RELAXED);
        if (gap.ns >= 100000000ull)
            KPrintf("stall-watch   cpu %u: longest tick gap %lu ms ending %ld ms ago, before rip %lx pid %u, after rip %lx pid %u\n",
                    c, (unsigned long)(gap.ns / 1000000), (long)(now > gap.endNs ? (now - gap.endNs) / 1000000 : 0),
                    (unsigned long)gap.beforeRip, gap.beforePid, (unsigned long)gap.afterRip, gap.afterPid);
    }
}

#ifdef BROOK_REGISTER_TEST_HOOKS
void TestLockWatch(void*)
{
    static KMutex mutex;
    static SpinLock spin;
    KMutexLock(&mutex);
    SchedulerSleepMs(200);
    KMutexUnlock(&mutex);
    SpinLockAcquire(&spin);
    const uint64_t start=NowNs();
    while(NowNs()-start<150000000ull)__asm__ volatile("pause" ::: "memory");
    SpinLockRelease(&spin);
    KPrintf("BL_LOCK_WATCH_FIXTURE_DONE\n");
}
#endif

void Watcher(void*) {
    uint64_t prev = NowNs();
    for (;;) {
        __atomic_store_n(&g_watcherCpuBefore, SmpCurrentCpuIndex(), __ATOMIC_RELAXED);
        SchedulerSleepMs(50);
        __atomic_store_n(&g_watcherCpuAfter, SmpCurrentCpuIndex(), __ATOMIC_RELAXED);
        const uint64_t now = NowNs();
        const uint64_t late = now - prev > 50000000ull ? (now - prev - 50000000ull) / 1000000 : 0;
        prev = now;
        const char* t = __atomic_exchange_n(&g_trigger, static_cast<const char*>(nullptr), __ATOMIC_ACQ_REL);
        if (late > 500) Dump("watcher woke late", late);
        else if (t) Dump(t, late);
        HardLockupHarvest();
        LockWatchReport();
    }
}
}  // namespace

void StallWatchTick(uint64_t rip) {
    const uint32_t c = SmpCurrentCpuIndex();
    if (c >= MAX_CPUS) return;
    CpuStamp& s = g_stamp[c];
    const Process* p = ProcessCurrent();
    const uint64_t now = NowNs();
    const uint64_t previousNs = __atomic_load_n(&s.ns, __ATOMIC_RELAXED);
    if (previousNs && now > previousNs && now - previousNs > __atomic_load_n(&g_gap[c].ns, __ATOMIC_RELAXED)) {
        CpuGap& gap = g_gap[c];  // written only by this CPU's tick
        gap.beforeRip = s.rip; gap.beforePid = s.pid;
        gap.afterRip = rip; gap.afterPid = p ? uint32_t(p->pid) : 0u;
        gap.endNs = now;
        __atomic_store_n(&gap.ns, now - previousNs, __ATOMIC_RELAXED);
    }
    if (previousNs && now > previousNs && now - previousNs >= 100000000ull) {
        CpuGap& recent = g_recentGap[c];  // written only by this CPU's tick
        recent.beforeRip = s.rip; recent.beforePid = s.pid;
        recent.afterRip = rip; recent.afterPid = p ? uint32_t(p->pid) : 0u;
        recent.endNs = now;
        __atomic_store_n(&recent.ns, now - previousNs, __ATOMIC_RELAXED);
        ++g_recentGaps[c];
    }
    __atomic_fetch_add(&s.sequence,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&s.rip, rip, __ATOMIC_RELAXED);
    __atomic_store_n(&s.pid, p ? uint32_t(p->pid) : 0u, __ATOMIC_RELAXED);
    for (unsigned i = 0; i + 1 < sizeof(s.name); ++i) {
        const char ch = p ? p->name[i] : 0;
        __atomic_store_n(&s.name[i], ch, __ATOMIC_RELAXED);
        if (!ch) break;
    }
    __atomic_store_n(&s.ticks, s.ticks + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s.ns,now,__ATOMIC_RELAXED);
    __atomic_fetch_add(&s.sequence,1u,__ATOMIC_RELEASE);
}

void StallWatchTrigger(const char* why) { __atomic_store_n(&g_trigger, why, __ATOMIC_RELEASE); }

bool StallWatchLockWatchImageDefault(bool& enabled) {
    const int state = __atomic_load_n(&g_lockWatchImage, __ATOMIC_ACQUIRE);
    enabled = state > 0;
    return state >= 0;
}

void StallWatchStart() {
    constexpr char flag[] = "lock-watch";
    const auto requested = BootFeatureOverride(flag);
    auto* marker = VfsOpen("/etc/lock-watch", VFS_O_STREAM);
    if (marker) VfsRelease(marker);
    const bool imageEnabled = marker != nullptr;
    __atomic_store_n(&g_lockWatchImage, imageEnabled ? 1 : 0, __ATOMIC_RELEASE);
    const bool enabled = features::ResolveBootSwitch(requested, imageEnabled);
    if (enabled) {
        LockWatchEnable();
#ifdef BROOK_REGISTER_TEST_HOOKS
        if (auto* test=VfsOpen("/etc/lock-watch-test", VFS_O_STREAM)) {
            VfsRelease(test);
            if(auto* probe=KernelThreadCreate("lock_watch_test",TestLockWatch,nullptr,2))
                SchedulerAddProcess(probe);
        }
#endif
    }
    if (requested.data && enabled == __atomic_load_n(&g_lockWatchEnabled, __ATOMIC_ACQUIRE))
        BootFeatureApplied(flag);
    Process* t = KernelThreadCreate("stall_watch", Watcher, nullptr, 0);
    if (t) SchedulerAddProcess(t);
    else KPrintf("stall-watch: thread create failed\n");
}
}  // namespace brook
