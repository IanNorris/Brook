#include "fido_hidraw.h"
#include "kernel_constinit.h"

#include "devtmpfs.h"
#include "device_discovery.h"
#include "fd_table.h"
#include "module.h"
#include "scheduler.h"
#include "serial.h"
#include "spinlock.h"
#include "string.h"
#include "sync/kmutex.h"
#include "syscall_internal.h"
#include "tmpfs.h"
#include "tsc_clock.h"
#include "user_copy.h"
#include "vfs.h"

namespace brook {

namespace {
constexpr uint32_t HidrawMajor = 240; // Brook-local dynamic character major.
constexpr unsigned MaxDevices = 8, MaxFiles = 32, QueueDepth = 16;

struct HidrawDevice {
    uint32_t identity;
    uint16_t vendor, product;
    unsigned descBytes;
    bool live, published, outgoing, queuedOutput;
    unsigned outHead, outCount;
    uint8_t outReports[HidrawOutputDepth][HidrawReportBytes];
    HidrawQueueOutput output;
    void* cookie;
    uint8_t descriptor[HidrawDescriptorLimit];
};

// Registration, tmpfs publication and removal can sleep. The IRQ lock only
// protects the bounded registry and queues. The two locks are never acquired
// in reverse order, and no driver or VFS callback runs under the IRQ lock.
KMutex publishLock{};
IrqSpinLock stateLock{};
Tmpfs* deviceFs;
HidrawDevice devices[MaxDevices];
uint32_t nextIdentity = 1;
uint64_t nextOpen = 1;

// Records are collected under a try-lock only. An IRQ may interrupt a
// recorder on this CPU, so it drops metadata instead of waiting.
struct TraceRing {
    HidrawTraceEvent events[HidrawTraceCapacity];
    uint64_t capture, total, busy, lastUs;
    bool enabled, locked;
};
BROOK_CONSTINIT TraceRing trace{};

bool TraceEnter() { return !__atomic_exchange_n(&trace.locked, true, __ATOMIC_ACQUIRE); }
void TraceLeave() { __atomic_store_n(&trace.locked, false, __ATOMIC_RELEASE); }
uint64_t ActiveTrace() {
    return __atomic_load_n(&trace.enabled, __ATOMIC_ACQUIRE)
        ? __atomic_load_n(&trace.capture, __ATOMIC_RELAXED) : 0;
}

void StoreTrace(uint64_t capture, HidrawTraceEvent event) {
    if (!capture) return;
    if (!TraceEnter()) {
        __atomic_add_fetch(&trace.busy, 1, __ATOMIC_RELAXED);
        return;
    }
    if (ActiveTrace() == capture) {
        uint64_t ns = 0;
        if (!ReadStableElapsedClockNs(&ns)) ns = ApicTickCount() * 1000000ULL;
        event.monoUs = ns / 1000;
        if (event.monoUs < trace.lastUs) event.monoUs = trace.lastUs;
        trace.lastUs = event.monoUs;
        event.sequence = ++trace.total;
        trace.events[(event.sequence - 1) % HidrawTraceCapacity] = event;
    }
    TraceLeave();
}


HidrawDevice* Find(uint32_t identity)
{
    if (!identity) return nullptr;
    for (auto& device : devices)
        if (device.identity == identity) return &device;
    return nullptr;
}

uint32_t Minor(uint64_t rdev)
{
    return (rdev & 0xff) | ((rdev >> 12) & 0xffffff00);
}

void NodeName(unsigned index, char (&name)[8])
{
    memcpy(name, "hidraw0", sizeof(name));
    name[6] += index;
}

void Publish(HidrawDevice& device)
{
    if (!deviceFs || device.published) return;
    const auto saved = IrqSpinLockAcquire(&stateLock);
    const bool live = device.live;
    IrqSpinLockRelease(&stateLock, saved);
    if (!live) return;
    char name[8];
    NodeName(&device - devices, name);
    int error = TmpfsSeedEntry(deviceFs, name, 0020600, DevEncode(HidrawMajor, device.identity),
                               nullptr, 1000, 1000);
    if (error) SerialPrintf("USB_FIDO_NODE name=%s error=%d\n", name, error);
    else SerialPrintf("USB_FIDO_NODE name=%s identity=%u\n", name, device.identity);
    device.published = !error;
    if (device.published)
        DeviceDiscoveryAddHidraw(&device - devices, device.identity, device.vendor, device.product,
                                 device.descriptor, device.descBytes);
}
} // namespace

bool HidrawTraceSet(bool enabled) {
    if (!TraceEnter()) return false;
    if (enabled) {
        __atomic_add_fetch(&trace.capture, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&trace.busy, 0, __ATOMIC_RELAXED);
        trace.total = trace.lastUs = 0;
    }
    __atomic_store_n(&trace.enabled, enabled, __ATOMIC_RELEASE);
    TraceLeave();
    return true;
}

bool HidrawTraceRead(uint64_t after, HidrawTraceSnapshot& out) {
    if (!TraceEnter()) return false;
    out.enabled = __atomic_load_n(&trace.enabled, __ATOMIC_RELAXED);
    out.capture = __atomic_load_n(&trace.capture, __ATOMIC_RELAXED);
    out.total = trace.total;
    out.busyDrops = __atomic_load_n(&trace.busy, __ATOMIC_RELAXED);
    out.count = 0;
    if (after < trace.total) {
        const uint64_t oldest = trace.total > HidrawTraceCapacity ? trace.total - HidrawTraceCapacity + 1 : 1;
        uint64_t first = after + 1;
        if (first < oldest) first = oldest;
        for (; first <= trace.total && out.count < HidrawTraceBatch; ++first)
            out.events[out.count++] = trace.events[(first - 1) % HidrawTraceCapacity];
    }
    TraceLeave();
    return true;
}

struct HidrawTraceReady {
    uint64_t epoch = 0;
    uint32_t requested = 0, ready = 0;
    bool armed = false;
};

struct HidrawFile {
    uint32_t refs;
    uint32_t identity;
    uint64_t open;
    HidrawTraceReady observations[2];
    VnodeStat metadata;
    unsigned head, count;
    uint8_t reports[QueueDepth][HidrawReportBytes];
};

namespace {
BROOK_CONSTINIT HidrawFile files[MaxFiles]{};

// Called with stateLock held while reading file-local state. Trace
// publication never waits and has no callbacks or allocation.
void TraceFile(uint64_t capture, const HidrawFile& file, HidrawTraceOp op,
               uint32_t requested, int32_t result, uint32_t ready = 0,
               const uint8_t* packet = nullptr) {
    if (!capture) return;
    const auto* device = Find(file.identity);
    StoreTrace(capture, {.open=file.open, .endpoint=file.identity, .requested=requested, .ready=ready,
                         .result=result, .queued=uint16_t(file.count),
                         .outQueued=uint16_t(device ? device->outCount : 0), .op=op,
                         .packet=HidrawTraceHeader(packet, HidrawReportBytes)});
}

HidrawTraceReady& TraceObservation(HidrawFile& file, HidrawObserve origin) {
    return file.observations[origin == HidrawObserve::Poll ? 0 : 1];
}

uint32_t FileReady(const HidrawFile& file, uint32_t events) {
    const auto* device = Find(file.identity);
    constexpr uint32_t In = 1, Out = 4, Err = 8, Hup = 16;
    if (!device || !device->live) return Err | Hup;
    const bool writable = !device->outgoing ||
        (device->queuedOutput && device->outCount < HidrawOutputDepth);
    return events & ((file.count ? In : 0) | (writable ? Out : 0));
}


int64_t TraceIo(uint64_t capture, const HidrawFile& file, HidrawTraceOp op, uint64_t requested,
                int64_t result, const uint8_t* packet = nullptr) {
    if (capture) {
        const auto saved = IrqSpinLockAcquire(&stateLock);
        TraceFile(capture, file, op, requested > 0xffffffffu ? 0xffffffffu : uint32_t(requested),
                  int32_t(result), 0, packet);
        IrqSpinLockRelease(&stateLock, saved);
    }
    return result;
}

int ReadReport(HidrawFile& file, uint8_t* out)
{
    const auto saved = IrqSpinLockAcquire(&stateLock);
    auto* device = Find(file.identity);
    int result = -EAGAIN;
    if (!device || !device->live) result = -ENODEV;
    else if (file.count) {
        memcpy(out, file.reports[file.head], HidrawReportBytes);
        file.head = (file.head + 1) % QueueDepth;
        --file.count;
        result = HidrawReportBytes;
    }
    IrqSpinLockRelease(&stateLock, saved);
    return result;
}
} // namespace

static uint32_t Attach(uint16_t vendor, uint16_t product, const uint8_t* desc, unsigned size,
                       HidrawQueueOutput output, void* cookie, bool queued)
{
    if (!desc || !size || size > HidrawDescriptorLimit || !output) return 0;
    const uintptr_t callback = reinterpret_cast<uintptr_t>(output);
    if (!ModuleRetainAddresses(&callback, 1)) return 0;
    KMutexLock(&publishLock);
    const auto saved = IrqSpinLockAcquire(&stateLock);
    HidrawDevice* found = nullptr;
    for (auto& device : devices) {
        if (!device.identity && nextIdentity) {
            device.identity = nextIdentity++;
            device.vendor = vendor;
            device.product = product;
            device.descBytes = size;
            device.output = output;
            device.queuedOutput = queued;
            device.cookie = cookie;
            memcpy(device.descriptor, desc, size);
            found = &device;
            break;
        }
    }
    IrqSpinLockRelease(&stateLock, saved);
    const uint32_t identity = found ? found->identity : 0;
    KMutexUnlock(&publishLock);
    return identity;
}

uint32_t HidrawAttach(uint16_t vendor, uint16_t product, const uint8_t* desc, unsigned size,
                      HidrawQueueOutput output, void* cookie)
{
    return Attach(vendor, product, desc, size, output, cookie, false);
}

uint32_t HidrawAttachQueued(uint16_t vendor, uint16_t product, const uint8_t* desc, unsigned size,
                            HidrawQueueOutput output, void* cookie)
{
    return Attach(vendor, product, desc, size, output, cookie, true);
}

void HidrawActivate(uint32_t identity)
{
    KMutexLock(&publishLock);
    const auto saved = IrqSpinLockAcquire(&stateLock);
    auto* device = Find(identity);
    if (device) device->live = true;
    IrqSpinLockRelease(&stateLock, saved);
    if (device) Publish(*device);
    KMutexUnlock(&publishLock);
}

void HidrawDetach(uint32_t identity)
{
    KMutexLock(&publishLock);
    const auto saved = IrqSpinLockAcquire(&stateLock);
    auto* device = Find(identity);
    if (device) {
        device->live = false;
        const auto capture = ActiveTrace();
        if (capture) for (const auto& file : files)
            if (file.refs && file.identity == identity)
                TraceFile(capture, file, HidrawTraceOp::Disconnect, 0, -ENODEV, FileReady(file, 0));
    }
    IrqSpinLockRelease(&stateLock, saved);
    if (device) {
        if (device->published) {
            char name[8];
            NodeName(device - devices, name);
            TmpfsRemoveCharDevice(deviceFs, name, DevEncode(HidrawMajor, identity));
            DeviceDiscoveryRemoveHidraw(device - devices, identity);
        }
        const auto reset = IrqSpinLockAcquire(&stateLock);
        *device = {};
        IrqSpinLockRelease(&stateLock, reset);
    }
    KMutexUnlock(&publishLock);
}

void HidrawReceive(uint32_t identity, const uint8_t* report)
{
    const auto capture = ActiveTrace();
    const auto saved = IrqSpinLockAcquire(&stateLock);
    auto* device = Find(identity);
    if (device && device->live) {
        for (auto& file : files) {
            if (!file.refs || file.identity != identity) continue;
            if (file.count == QueueDepth) {
                if (capture) TraceFile(capture, file, HidrawTraceOp::InputDropped,
                                       HidrawReportBytes, -28 /* ENOSPC */, FileReady(file, 5));
                continue;
            }
            memcpy(file.reports[(file.head + file.count) % QueueDepth], report, HidrawReportBytes);
            ++file.count;
            if (capture) TraceFile(capture, file, HidrawTraceOp::Input, HidrawReportBytes,
                                   HidrawReportBytes, FileReady(file, 5), report);
        }
    }
    IrqSpinLockRelease(&stateLock, saved);
}

static void ClearOutput(HidrawDevice& device)
{
    // Dropped reports must not survive the endpoint or remain in free slots.
    memset(device.outReports, 0, sizeof(device.outReports));
    device.outgoing = false;
    device.outHead = device.outCount = 0;
}

bool HidrawRetireOutput(uint32_t identity, bool ok, uint8_t* next)
{
    const auto saved = IrqSpinLockAcquire(&stateLock);
    bool dispatch = false;
    if (auto* device = Find(identity); device && device->live && (!ok || device->outgoing)) {
        if (!ok || (device->outCount && !next)) {
            device->live = false;
            ClearOutput(*device);
            ok = false;
        } else if (device->outCount) {
            auto& report = device->outReports[device->outHead];
            memcpy(next, report, HidrawReportBytes);
            memset(report, 0, sizeof(report));
            device->outHead = (device->outHead + 1) % HidrawOutputDepth;
            --device->outCount;
            dispatch = true;
        } else {
            device->outgoing = false;
        }
        const auto capture = ActiveTrace();
        if (capture) for (const auto& file : files) {
            if (!file.refs || file.identity != identity) continue;
            TraceFile(capture, file, HidrawTraceOp::OutputComplete,
                      HidrawReportBytes, ok ? 0 : -EIO, FileReady(file, 5));
            if (dispatch) TraceFile(capture, file, HidrawTraceOp::OutputDispatch,
                                    HidrawReportBytes, HidrawReportBytes, FileReady(file, 5), next);
        }
    }
    IrqSpinLockRelease(&stateLock, saved);
    return dispatch;
}

void HidrawOutputComplete(uint32_t identity, bool ok)
{
    (void)HidrawRetireOutput(identity, ok, nullptr);
}

void HidrawTransportFailed(uint32_t identity)
{
    HidrawOutputComplete(identity, false);
}

void HidrawMount(Tmpfs* fs)
{
    KMutexLock(&publishLock);
    deviceFs = fs;
    for (auto& device : devices) Publish(device);
    KMutexUnlock(&publishLock);
}

bool HidrawDeviceNumber(uint64_t rdev)
{
    return ((rdev >> 8) & 0xfff) == HidrawMajor;
}

int HidrawOpen(Process* proc, const VnodeStat& stat, uint32_t flags)
{
    const auto capture = ActiveTrace();
    const auto identity = Minor(stat.rdev);
    if ((flags & 3) == 3) {
        StoreTrace(capture, {.endpoint=identity, .requested=flags, .result=-EINVAL, .op=HidrawTraceOp::Open});
        return -EINVAL;
    }
    const auto saved = IrqSpinLockAcquire(&stateLock);
    const auto* device = Find(identity);
    HidrawFile* acquired = nullptr;
    int error = -ENODEV;
    if (device && device->live) {
        error = -EMFILE;
        for (auto& file : files) {
            if (file.refs) continue;
            file.refs = 1;
            file.identity = identity;
            file.open = nextOpen++;
            file.observations[0] = file.observations[1] = {};
            file.metadata = stat;
            file.head = file.count = 0;
            acquired = &file;
            break;
        }
    }
    const uint64_t open = acquired ? acquired->open : 0;
    IrqSpinLockRelease(&stateLock, saved);
    const int fd = acquired
        ? FdAlloc(proc, FdType::DevHidraw, acquired, flags, 0, (flags & 0x80000) != 0) : error;
    StoreTrace(capture, {.open=open, .endpoint=identity, .requested=flags, .result=fd, .op=HidrawTraceOp::Open});
    if (acquired && fd < 0) HidrawUnref(acquired);
    return fd;
}

void HidrawRef(HidrawFile* file)
{
    const auto saved = IrqSpinLockAcquire(&stateLock);
    ++file->refs;
    IrqSpinLockRelease(&stateLock, saved);
}

void HidrawUnref(HidrawFile* file)
{
    const auto saved = IrqSpinLockAcquire(&stateLock);
    if (!--file->refs) {
        const auto capture = ActiveTrace();
        if (capture) TraceFile(capture, *file, HidrawTraceOp::Close, 0, 0);
    }
    IrqSpinLockRelease(&stateLock, saved);
}

uint32_t HidrawReady(HidrawFile* file, uint32_t events, HidrawObserve origin)
{
    const auto saved = IrqSpinLockAcquire(&stateLock);
    const uint32_t ready = FileReady(*file, events);
    if (const auto capture = origin == HidrawObserve::None ? 0 : ActiveTrace()) {
        auto& observation = TraceObservation(*file, origin);
        const bool poll = origin == HidrawObserve::Poll;
        if (observation.epoch != capture) observation = {.epoch=capture};
        if (observation.armed && ready) {
            TraceFile(capture, *file, poll ? HidrawTraceOp::PollRescanReady : HidrawTraceOp::EpollRescanReady,
                      events, 0, ready);
            observation.armed = false;
        }
        if (observation.requested != events || observation.ready != ready) {
            TraceFile(capture, *file, poll ? HidrawTraceOp::PollReady : HidrawTraceOp::EpollReady,
                      events, 0, ready);
            observation.requested = events;
            observation.ready = ready;
        }
    }
    IrqSpinLockRelease(&stateLock, saved);
    return ready;
}

void HidrawTraceFallback(HidrawFile* file, uint32_t events, HidrawObserve origin)
{
    const auto capture = ActiveTrace();
    if (!capture) return;
    const auto saved = IrqSpinLockAcquire(&stateLock);
    auto& observation = TraceObservation(*file, origin);
    if (observation.epoch != capture) observation = {.epoch=capture};
    if (!observation.armed && !FileReady(*file, events)) {
        TraceFile(capture, *file,
                  origin == HidrawObserve::Poll ? HidrawTraceOp::PollFallback : HidrawTraceOp::EpollFallback,
                  events, 5);
        observation.armed = true;
    }
    IrqSpinLockRelease(&stateLock, saved);
}

void HidrawStat(HidrawFile* file, VnodeStat& stat)
{
    stat = file->metadata;
}

int64_t HidrawRead(FdEntry* entry, uint64_t buffer, uint64_t bytes)
{
    auto& file = *static_cast<HidrawFile*>(entry->handle);
    const auto capture = ActiveTrace();
    const uint64_t requested = bytes;
    const auto finish = [&](int64_t result, const uint8_t* packet = nullptr) {
        return TraceIo(capture, file, HidrawTraceOp::Read, requested, result, packet);
    };
    if ((FdStatus(entry) & 3) == 1) return finish(-EBADF);
    if (!bytes) return finish(0);
    if (bytes > HidrawReportBytes) bytes = HidrawReportBytes;
    if (!UserBufferWritable(buffer, bytes)) return finish(-EFAULT);
    uint8_t report[HidrawReportBytes];
    while (true) {
        const int result = ReadReport(file, report);
        if (result > 0) {
            return CopyToUser(buffer, report, bytes) ? finish(static_cast<int64_t>(bytes), report)
                                                    : finish(-EFAULT);
        }
        if (result != -EAGAIN || (FdStatus(entry) & 0x800)) return finish(result);
        if (HasPendingSignals()) return finish(-EINTR);
        SchedulerSleepMs(5);
    }
}

int64_t HidrawWrite(FdEntry* entry, uint64_t buffer, uint64_t bytes, bool user)
{
    auto& file = *static_cast<HidrawFile*>(entry->handle);
    const auto capture = ActiveTrace();
    const auto finish = [&](int64_t result, const uint8_t* packet = nullptr) {
        return TraceIo(capture, file, HidrawTraceOp::Write, bytes, result, packet);
    };
    if ((FdStatus(entry) & 3) == 0) return finish(-EBADF);
    if (bytes != HidrawReportBytes + 1) return finish(-EINVAL);
    uint8_t report[HidrawReportBytes + 1];
    if (user) {
        if (!CopyFromUser(report, buffer, bytes)) return finish(-EFAULT);
    } else memcpy(report, reinterpret_cast<const void*>(buffer), bytes);
    if (report[0]) return finish(-EINVAL); // Zero report ID for unnumbered writes.
    while (true) {
        const auto saved = IrqSpinLockAcquire(&stateLock);
        auto* device = Find(file.identity);
        const bool live = device && device->live;
        HidrawQueueOutput queue = nullptr;
        void* cookie = nullptr;
        bool queued = false;
        if (live && !device->outgoing) {
            device->outgoing = true;
            queue = device->output;
            cookie = device->cookie;
        } else if (live && device->queuedOutput && device->outCount < HidrawOutputDepth) {
            const unsigned tail = (device->outHead + device->outCount) % HidrawOutputDepth;
            memcpy(device->outReports[tail], report + 1, HidrawReportBytes);
            ++device->outCount;
            queued = true;
        }
        IrqSpinLockRelease(&stateLock, saved);
        if (!live) return finish(-ENODEV);
        if (queued) return finish(bytes, report + 1);
        if (queue) {
            int error = queue(cookie, file.identity, report + 1);
            if (!error) return finish(bytes, report + 1);
            HidrawOutputComplete(file.identity, false);
            return finish(error);
        }
        if (FdStatus(entry) & 0x800) return finish(-EAGAIN);
        if (HasPendingSignals()) return finish(-EINTR);
        SchedulerSleepMs(5);
    }
}

int64_t HidrawIoctl(HidrawFile* file, uint64_t cmd, uint64_t arg)
{
    constexpr uint64_t GetSize = 0x80044801, GetDesc = 0x90044802, GetInfo = 0x80084803;
    if (cmd != GetSize && cmd != GetDesc && cmd != GetInfo) return -25; // ENOTTY
    uint32_t limit = HidrawDescriptorLimit;
    if (cmd == GetDesc && !CopyFromUser(&limit, arg, sizeof(limit))) return -EFAULT;
    if (limit > 4096) return -EINVAL;

    struct RawInfo { uint32_t bus; uint16_t vendor, product; };
    RawInfo info{};
    uint8_t descriptor[HidrawDescriptorLimit];
    uint32_t length = 0;
    const auto saved = IrqSpinLockAcquire(&stateLock);
    const auto* device = Find(file->identity);
    if (device && device->live) {
        info = {3, device->vendor, device->product}; // BUS_USB
        length = device->descBytes;
        if (cmd == GetDesc) memcpy(descriptor, device->descriptor, length);
    }
    IrqSpinLockRelease(&stateLock, saved);
    if (!length) return -ENODEV;
    if (cmd == GetInfo) return CopyToUser(arg, &info, sizeof(info)) ? 0 : -EFAULT;
    if (cmd == GetSize) return CopyToUser(arg, &length, sizeof(length)) ? 0 : -EFAULT;
    if (limit > length) limit = length;
    return CopyToUser(arg + sizeof(limit), descriptor, limit) ? 0 : -EFAULT;
}

} // namespace brook
