#include "flight_recorder_runtime.h"

#include "boot_features.h"
#include "boot_timing_runtime.h"
#include "debug_epoch.h"
#include "flight_profile_format.h"
#include "kprintf.h"
#include "memory/heap.h"
#include "memory/oom_policy.h"
#include "memory/physical_memory.h"
#include "process.h"
#include "rtc.h"
#include "scheduler.h"
#include "smp.h"
#include "tsc_clock.h"
#include "vfs_path.h"
#include "writable_desktop.h"
#include "../../shared/boot_protocol/boot_protocol.h"

namespace brook {
bool g_flightRecorderEnabled{};
namespace {
using namespace flight;

constexpr char Feature[] = "flight-recorder";
constexpr uint16_t HistoryChunks = 4352, ReserveChunks = 160;
constexpr uint16_t TotalChunks = HistoryChunks + ReserveChunks;

TaskDirectory g_tasks;
TaskSlot* g_taskSlots;
Shard g_shards[MaxProfileCpus];
Chunk* g_chunks[MaxProfileCpus];
Snapshot g_snapshots[MaxProfileCpus];
Process* g_worker;
uint32_t g_cpuCount;
const char* g_admission = "off";
uint64_t g_cutoff, g_requestId, g_saved, g_badClock, g_busyRequests, g_taskMisses;
int g_lastError;
bool g_publicationUnsynced;
enum Request : uint32_t { Idle, Filling, Pending, Saving };
uint32_t g_request;

void Count(uint64_t& value) { __atomic_add_fetch(&value, 1, __ATOMIC_RELAXED); }
uint64_t Load(const uint64_t& value) { return __atomic_load_n(&value, __ATOMIC_RELAXED); }

bool ClockUs(uint64_t& us)
{
    uint64_t ns{};
#if defined(BROOK_GENERIC_INSTALL)
    // This branch has the calibrated native clock but no IRQ-safe stable
    // pvclock reader. The unreviewed generic recorder remains unavailable.
    const bool clock = !KvmClockAvailable() && TscClockAvailable() && (ns = TscClockReadNs()) != 0;
#else
    const bool clock = ReadStableElapsedClockNs(&ns);
#endif
    if (!clock) {
        Count(g_badClock);
        return false;
    }
    us = ns / 1000;
    return true;
}

TaskToken Token(const Process* process)
{
    return process ? __atomic_load_n(&process->flightTaskToken, __ATOMIC_ACQUIRE) : 0;
}

bool HasBytes(const uint8_t* data, uint32_t size)
{
    for (uint32_t i = 0; i < size; ++i) if (data[i]) return true;
    return false;
}

ProfileHeader MakeHeader()
{
    ProfileHeader header;
    header.cpuCount = g_cpuCount;
    header.cutoffUs = g_cutoff;
    header.wallSeconds = RtcNow();
    BootStick stick{};
    if (BootTimingHandoffStick(&stick) && HasBytes(stick.kernelSha256, sizeof(stick.kernelSha256))) {
        for (unsigned i = 0; i < sizeof(stick.kernelSha256); ++i)
            header.storedKernelDigest[i] = stick.kernelSha256[i];
        header.identityFlags |= StoredKernelDigestKnown;
    }
    BootCatalogHandoff catalog{};
    if (BootTimingHandoffCatalog(&catalog) && catalog.id) {
        header.catalogId = catalog.id;
        header.identityFlags |= CatalogIdKnown;
    }
    char bootId[33]{};
    DebugEpochCopy(bootId);
    if (DebugEpochMatches(bootId)) {
        for (unsigned i = 0; i < 32; ++i) header.bootId[i] = bootId[i];
        header.identityFlags |= BootIdKnown;
    }
    return header;
}

struct Path {
    VfsPath handle{};
    ~Path() { VfsPathRelease(handle); }
};

struct OpenNode {
    Vnode* node{};
    ~OpenNode() { if (node) VfsClose(node); }
};

int OpenDirectory(const Path& root, const Path& parent, const char* leaf,
                  uint16_t createMode, uint32_t uid, uint32_t gid, bool privateStage, Path& out)
{
    int error = VfsPathResolve(root.handle, parent.handle, leaf, &out.handle, false);
    bool created = false;
    if (error == -2) {
        error = VfsMkdirAt(root.handle, parent.handle, leaf, createMode, 0);
        created = !error;
        if (!error || error == -17)
            error = VfsPathResolve(root.handle, parent.handle, leaf, &out.handle, false);
    }
    if (error) return error;
    VnodeStat st{};
    if ((error = VfsPathStat(out.handle, &st))) return error;
    if (!st.isDir || st.isSymlink || out.handle.attachment != parent.handle.attachment) return -20;
    if (privateStage) return st.uid == 0 && st.gid == 0 && (st.mode & 07777) == 0700 ? 0 : -13;
    if (st.uid == uid && st.gid == gid) return 0;
    if (!created || st.uid != 0 || (st.mode & 07777) != createMode) return -13;
    OpenNode dir{VfsPathOpen(out.handle, VFS_O_READ, &error)};
    return dir.node ? VfsChown(dir.node, uid, gid) : (error ? error : -5);
}

void FileNames(uint64_t wall, char (&name)[40], char (&temporary)[41])
{
    // RTC date helpers describe local wall time, as does the desktop clock.
    char date[11]{}, time[9]{};
    RtcFormatDate(date, wall);
    RtcFormatTime(time, wall, true);
    unsigned n = 0;
    for (char ch : "brook-profile-") if (ch) name[n++] = ch;
    for (unsigned i = 0; i < 10; ++i) if (date[i] != '-') name[n++] = date[i];
    name[n++] = '-';
    for (unsigned i = 0; i < 8; ++i) if (time[i] != ':') name[n++] = time[i];
    for (char ch : ".prof") name[n++] = ch;

    // A new request after a failed boot cannot clobber an older partial file.
    n = 0;
    for (char ch : "pending-") if (ch) temporary[n++] = ch;
    const uint64_t parts[] = {wall, g_requestId};
    for (const auto value : parts) {
        for (int shift = 60; shift >= 0; shift -= 4)
            temporary[n++] = "0123456789abcdef"[(value >> shift) & 15];
    }
}

int Save(const ProfileHeader& header, bool& published)
{
    if (!WritableDesktopRead().ready || !header.wallSeconds) return -19;
    Path root, home, backing, profiles, stage;
    int error = VfsPathRoot(&root.handle);
    if (!error) error = VfsPathResolve(root.handle, root.handle, "/data/home", &home.handle, false);
    if (!error) error = VfsPathResolve(root.handle, root.handle, "/nix/home/brook", &backing.handle, false);
    if (error) return error;
    if (!VfsPathSameObject(home.handle, backing.handle)) return -18;
    VnodeStat st{};
    if ((error = VfsPathStat(home.handle, &st))) return error;
    if (!st.isDir || st.isSymlink) return -20;
    if ((error = OpenDirectory(root, home, "Profiles", 0755, st.uid, st.gid, false, profiles))) return error;
    if ((error = OpenDirectory(root, profiles, ".brook-flight-private", 0700, 0, 0, true, stage))) return error;
    OpenNode outputDir{VfsPathOpen(profiles.handle, VFS_O_READ, &error)};
    if (!outputDir.node) return error ? error : -5;

    char name[40]{}, temporary[41]{};
    FileNames(header.wallSeconds, name, temporary);

    int openError = 0;
    OpenNode file{VfsOpenAt(root.handle, stage.handle, temporary,
                           VFS_O_CREATE | VFS_O_EXCL | VFS_O_WRITE, 0600, 0, &openError, false)};
    if (!file.node) return openError ? openError : -5;
    const auto publication = PublishProfile([&] {
        char buffer[64 * 1024];
        uint32_t used = 0;
        uint64_t offset = 0;
        auto flush = [&] {
            const int status = ProfilerWriteAll([&](const char* data, uint32_t bytes) {
                return VfsWrite(file.node, data, bytes, &offset);
            }, buffer, used);
            used = 0;
            return status;
        };
        int status = WriteProfile(header, g_snapshots, g_tasks, [&](const char* data, uint32_t bytes) {
            if (bytes > sizeof(buffer)) return -5;
            if (bytes > sizeof(buffer) - used) {
                if (const int error = flush()) return error;
            }
            __builtin_memcpy(buffer + used, data, bytes);
            used += bytes;
            return static_cast<int>(bytes);
        });
        if (!status) status = flush();
        if (!status) status = VfsChown(file.node, st.uid, st.gid);
        if (!status) status = VfsFsync(file.node);
        VfsClose(file.node);
        file.node = nullptr;
        return status;
    }, [&] {
        return VfsRenameNoReplaceAt(root.handle, stage.handle, temporary, profiles.handle, name);
    }, [&] {
        return VfsSyncFs(outputDir.node);
    }, [&] {
        (void)VfsRemoveAt(root.handle, stage.handle, temporary, false);
    });
    published = publication.published;
    if (!publication.error) KPrintf("FLIGHT_RECORDER: saved /data/home/Profiles/%s\n", name);
    return publication.error;
}

int Freeze()
{
    for (uint32_t cpu = 0; cpu < g_cpuCount; ++cpu) {
        unsigned trims = 0, waits = 0;
        for (;;) {
            switch (g_shards[cpu].TryFreeze(g_snapshots[cpu], g_requestId, g_cutoff)) {
            case FreezeResult::Ready: break;
            case FreezeResult::Invalid: return -5;
            case FreezeResult::NeedsReserve:
                if (trims >= ReserveChunks) return -16;
                if (g_shards[cpu].TrimOne(g_cutoff)) {
                    ++trims;
                    continue;
                }
                [[fallthrough]];
            case FreezeResult::Busy:
                if (waits++ >= 25) return -16;
                SchedulerSleepMs(1);
                continue;
            }
            break;
        }
    }
    return 0;
}

void Worker(void*)
{
    auto* self = ProcessCurrent();
    for (;;) {
        if (__atomic_load_n(&g_request, __ATOMIC_ACQUIRE) != Pending) {
            SchedulerBlock(self);
            continue;
        }
        __atomic_store_n(&g_request, Saving, __ATOMIC_RELEASE);
        int error = Freeze();
        bool published = false;
        if (!error) error = Save(MakeHeader(), published);
        for (uint32_t cpu = 0; cpu < g_cpuCount; ++cpu)
            while (g_snapshots[cpu].Active() && !g_shards[cpu].Release(g_snapshots[cpu]))
                SchedulerSleepMs(1);
        __atomic_store_n(&g_publicationUnsynced, published && error, __ATOMIC_RELAXED);
        __atomic_store_n(&g_lastError, error, __ATOMIC_RELAXED);
        if (error) KPrintf("FLIGHT_RECORDER: save error=%d published=%u\n", error, unsigned(published));
        else Count(g_saved);
        __atomic_store_n(&g_request, Idle, __ATOMIC_RELEASE);
    }
}

uint64_t ReservationBytes()
{
    return g_cpuCount * TotalChunks * sizeof(Chunk) + sizeof(TaskSlot) * MaxTaskSlots;
}

void ReleaseStorage()
{
    for (auto* chunks : g_chunks) kfree(chunks);
    kfree(g_taskSlots);
}
} // namespace

void FlightRecorderInit()
{
#if defined(BROOK_GENERIC_INSTALL)
    g_admission = "generic-boot-option-unavailable";
    return;
#endif
    const auto requested = BootFeatureOverride(Feature);
    if (!features::Matches(requested, "on")) {
        if (requested.data && features::Matches(requested, "off")) BootFeatureApplied(Feature);
        return;
    }
    uint64_t clock{};
    if (!ClockUs(clock)) { g_admission = "stable-clock-unavailable"; return; }
    g_cpuCount = SmpGetCpuCount();
    if (!g_cpuCount || g_cpuCount > MaxProfileCpus) { g_admission = "cpu-count-unsupported"; return; }

    if (PmmGetFreePageCount() < (ReservationBytes() + 4095) / 4096 + OomPolicy::HighPages) {
        g_admission = "insufficient-physical-headroom";
        return;
    }
    g_taskSlots = static_cast<TaskSlot*>(kmalloc(sizeof(TaskSlot) * MaxTaskSlots));
    if (!g_taskSlots || !g_tasks.Init(g_taskSlots, MaxTaskSlots)) {
        ReleaseStorage();
        g_admission = "allocation-failed";
        return;
    }
    for (unsigned i = 0; i < g_cpuCount; ++i) {
        g_chunks[i] = static_cast<Chunk*>(kmalloc(sizeof(Chunk) * TotalChunks));
        if (!g_chunks[i] || !g_shards[i].Init(g_chunks[i], TotalChunks, ReserveChunks, g_tasks)) {
            ReleaseStorage();
            g_admission = "allocation-failed";
            return;
        }
    }
    g_worker = KernelThreadCreate("flight-recorder", Worker, nullptr, 3);
    if (!g_worker) {
        ReleaseStorage();
        g_admission = "worker-creation-failed";
        return;
    }
    g_admission = "recording";
    __atomic_store_n(&g_flightRecorderEnabled, true, __ATOMIC_RELEASE);
    FlightRecorderNameTask(g_worker);
    SchedulerAddProcess(g_worker);
    BootFeatureApplied(Feature);
}

void FlightRecorderSample(uint64_t rip, bool userspace)
{
    const auto cpu = SmpCurrentCpuIndex();
    uint64_t us{};
    if (cpu < g_cpuCount && ClockUs(us)) g_shards[cpu].Sample(us, Token(ProcessCurrent()), rip, userspace);
}

void FlightRecorderSwitch(const Process* outgoing, const Process* incoming)
{
    if (outgoing == incoming) return;
    const auto cpu = SmpCurrentCpuIndex();
    uint64_t us{};
    if (cpu < g_cpuCount && ClockUs(us))
        g_shards[cpu].Switch(us, Token(outgoing), Token(incoming),
                             outgoing ? static_cast<uint32_t>(outgoing->state) : 0);
}

void FlightRecorderNameTask(Process* process)
{
    if (!FlightRecorderActive()) return;
    TaskIdentity identity{process->incarnation, process->tgid, process->pid, {}};
    const char* name = process->comm[0] ? process->comm : process->name;
    for (unsigned i = 0; i + 1 < sizeof(identity.name) && name[i]; ++i) identity.name[i] = name[i];
    const auto current = g_tasks.Register(identity);
    if (!current) Count(g_taskMisses);
    const auto previous = __atomic_exchange_n(&process->flightTaskToken, current, __ATOMIC_ACQ_REL);
    if (previous) (void)g_tasks.Retire(previous);
}

void FlightRecorderForgetTask(Process* process)
{
    if (!FlightRecorderActive()) return;
    const auto token = __atomic_exchange_n(&process->flightTaskToken, 0u, __ATOMIC_ACQ_REL);
    if (token) (void)g_tasks.Retire(token);
}

void FlightRecorderRequestSave()
{
    if (!FlightRecorderActive()) return;
    uint32_t expected = Idle;
    if (!__atomic_compare_exchange_n(&g_request, &expected, Filling, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        Count(g_busyRequests);
        return;
    }
    if (!ClockUs(g_cutoff)) {
        __atomic_store_n(&g_lastError, -5, __ATOMIC_RELAXED);
        __atomic_store_n(&g_request, Idle, __ATOMIC_RELEASE);
        return;
    }
    ++g_requestId;
    __atomic_store_n(&g_request, Pending, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker->pendingWakeup, 1, __ATOMIC_RELEASE);
}

void FlightRecorderPrintStatus()
{
    const bool active = FlightRecorderActive();
    KPrintf("FLIGHT_RECORDER: %s cpus=%u reserved_bytes=%lu request=%u saved=%lu busy=%lu "
            "clock_loss=%lu task_misses=%lu last_error=%d publication_unsynced=%u\n",
            g_admission, active ? g_cpuCount : 0,
            active ? ReservationBytes() : 0,
            __atomic_load_n(&g_request, __ATOMIC_ACQUIRE), Load(g_saved), Load(g_busyRequests),
            Load(g_badClock), Load(g_taskMisses), __atomic_load_n(&g_lastError, __ATOMIC_RELAXED),
            unsigned(__atomic_load_n(&g_publicationUnsynced, __ATOMIC_RELAXED)));
    if (!active) return;
    for (uint32_t i = 0; i < g_cpuCount; ++i) {
        const auto loss = g_shards[i].ReadLoss();
        KPrintf("FLIGHT_RECORDER: cpu=%u busy=%lu clock=%lu storage=%lu unknown=%lu overwrite=%lu\n",
                i, loss.busyEvents, loss.clockEvents, loss.storageEvents,
                loss.unknownTasks, loss.overwrittenRecords);
    }
}
}
