#include <cassert>
#include <cerrno>
#include <cstring>

#include "devtmpfs.h"
#include "device_discovery.h"
#include "epoll_edge.h"
#include "fd_table.h"
#include "fido_hidraw.h"
#include "process.h"
#include "serial.h"
#include "sync/kmutex.h"
#include "tmpfs.h"
#include "user_copy.h"
#include "vfs.h"

namespace brook {

void DeviceDiscoveryAddHidraw(unsigned, uint32_t, uint16_t, uint16_t, const void*, unsigned) {}
void DeviceDiscoveryRemoveHidraw(unsigned, uint32_t) {}

static FdEntry opened;
static OpenFile description;
static uint64_t published;
static uint32_t submitted;
static unsigned sleeps;
static uint32_t feedingIdentity;
static uint64_t traceClock;
bool KvmClockAvailable() { return false; }
bool KvmClockReadStableNs(uint64_t*) { return false; }
bool TscClockAvailable() { return true; }
uint64_t TscClockReadNs() { return ++traceClock * 1000; }
uint64_t ApicTickCount() { return 1; }

int FdAlloc(Process*, FdType type, void* handle, uint32_t flags, uint8_t, uint8_t)
{
    description.statusFlags = flags;
    opened.type = type;
    opened.handle = handle;
    opened.file = &description;
    return 0;
}

int TmpfsSeedEntry(Tmpfs*, const char* name, uint16_t mode, uint64_t device, const char*,
                   uint32_t uid, uint32_t gid)
{
    assert(!std::strcmp(name, "hidraw0") && mode == 0020600 && uid == 1000 && gid == 1000);
    assert(!published);
    published = device;
    return 0;
}
void TmpfsRemoveCharDevice(Tmpfs*, const char* name, uint64_t device)
{
    assert(!std::strcmp(name, "hidraw0") && device == published);
    published = 0;
}

extern "C" void SerialPrintf(const char*, ...) {}
bool ModuleRetainAddresses(const uintptr_t*, uint32_t) { return true; }
void KMutexLock(KMutex*) {}
void KMutexUnlock(KMutex*) {}
bool HasPendingSignals() { return false; }
bool UserBufferWritable(uint64_t address, uint64_t) { return address != 0; }
uint64_t CopyToUserBytes(uint64_t out, const void* in, uint64_t n)
{
    if (!out) return 0;
    std::memcpy(reinterpret_cast<void*>(out), in, n);
    return n;
}
uint64_t CopyFromUserBytes(void* out, uint64_t in, uint64_t n)
{
    if (!in) return 0;
    std::memcpy(out, reinterpret_cast<const void*>(in), n);
    return n;
}
extern "C" void SchedulerSleepMs(uint32_t ms)
{
    assert(ms == 5 && feedingIdentity);
    ++sleeps;
    uint8_t report[HidrawReportBytes] = {0x51};
    HidrawReceive(feedingIdentity, report);
    feedingIdentity = 0;
}

int queue(void*, uint32_t identity, const uint8_t* report)
{
    assert(report[0] == 0x23);
    submitted = identity;
    return 0;
}

static unsigned sentReports;
static uint8_t firstReport;
int queueFifo(void*, uint32_t identity, const uint8_t* report)
{
    submitted = identity;
    ++sentReports;
    firstReport = report[63];
    return 0;
}
} // namespace brook

int main()
{
    using namespace brook;
    constexpr uint8_t desc[] = {0x06, 0xd0, 0xf1, 0x09, 0x01};
    constexpr uint64_t getSize = 0x80044801, getDesc = 0x90044802, getInfo = 0x80084803;
    HidrawMount(reinterpret_cast<Tmpfs*>(1));
    const auto identity = HidrawAttach(0x1050, 0x0406, desc, sizeof(desc), queue, nullptr);
    assert(identity && !published);
    HidrawActivate(identity);
    auto makeStat = [](uint64_t dev) {
        VnodeStat metadata{};
        metadata.rdev = dev;
        metadata.uid = metadata.gid = 1000;
        metadata.mode = 0020600;
        metadata.ino = 9;
        return metadata;
    };
    const auto oldDevice = published;
    assert(oldDevice && HidrawOpen(nullptr, makeStat(oldDevice), 0x802) == 0);
    auto oldEntry = opened;
    auto* old = static_cast<HidrawFile*>(opened.handle);

    uint32_t size = 0;
    assert(HidrawIoctl(old, getSize, reinterpret_cast<uint64_t>(&size)) == 0 && size == sizeof(desc));
    struct { uint32_t size; uint8_t bytes[16]; } buffer{3, {}};
    assert(HidrawIoctl(old, getDesc, reinterpret_cast<uint64_t>(&buffer)) == 0);
    assert(!std::memcmp(buffer.bytes, desc, 3) && buffer.bytes[3] == 0);
    buffer.size = 4097;
    assert(HidrawIoctl(old, getDesc, reinterpret_cast<uint64_t>(&buffer)) == -EINVAL);
    assert(HidrawIoctl(old, getDesc, 0) == -EFAULT);
    assert(HidrawIoctl(old, 1, 0) == -ENOTTY);
    struct { uint32_t bus; uint16_t vid, pid; } info{};
    assert(HidrawIoctl(old, getInfo, reinterpret_cast<uint64_t>(&info)) == 0);
    assert(info.bus == 3 && info.vid == 0x1050 && info.pid == 0x0406);

    uint8_t report[65] = {0, 0x23};
    const auto address = reinterpret_cast<uint64_t>(report);
    assert(HidrawReady(old, 5) == 4);
    assert(HidrawRead(&opened, address, 64) == -EAGAIN);
    assert(HidrawWrite(&opened, address, 64, true) == -EINVAL);
    assert(HidrawWrite(&opened, address, 65, true) == 65 && submitted == identity);
    assert(HidrawReady(old, 5) == 0 && HidrawWrite(&opened, address, 65, true) == -EAGAIN);
    HidrawOutputComplete(identity, true);

    HidrawReceive(identity, report);
    HidrawReceive(identity, report);
    assert(HidrawReady(old, 5) == 5);
    assert(HidrawRead(&opened, address, 17) == 17);
    assert(HidrawRead(&opened, address, 65) == 64);
    assert(HidrawRead(&opened, address, 64) == -EAGAIN);
    description.statusFlags = 2;
    feedingIdentity = identity;
    assert(HidrawRead(&opened, address, 64) == 64 && report[0] == 0x51 && sleeps == 1);

    HidrawDetach(identity);
    assert(!published && HidrawReady(old, 1) == 24);
    assert(HidrawRead(&oldEntry, address, 64) == -ENODEV);
    assert(HidrawIoctl(old, getSize, reinterpret_cast<uint64_t>(&size)) == -ENODEV);
    const auto second = HidrawAttach(0x46f4, 5, desc, sizeof(desc), queue, nullptr);
    HidrawActivate(second);
    assert(second != identity && published != oldDevice);
    assert(HidrawOpen(nullptr, makeStat(oldDevice), 2) == -ENODEV);
    assert(HidrawOpen(nullptr, makeStat(published), 0x802) == 0);
    HidrawReceive(identity, report);
    assert(HidrawRead(&opened, address, 64) == -EAGAIN);
    HidrawReceive(second, report);
    assert(HidrawRead(&opened, address, 64) == 64);
    HidrawUnref(old);
    HidrawUnref(static_cast<HidrawFile*>(opened.handle));
    HidrawDetach(second);

    // The actual hidraw path reports level readiness on the next scan. It
    // also demonstrates the current edge-only compatibility gap without
    // inferring that Chromium uses an edge-triggered registration.
    const auto traced = HidrawAttach(0x1050, 0x116, desc, sizeof(desc), queue, nullptr);
    HidrawActivate(traced);
    assert(HidrawTraceSet(true));
    assert(HidrawOpen(nullptr, makeStat(published), 0x802) == 0);
    auto* key = static_cast<HidrawFile*>(opened.handle);
    HidrawTraceFallback(key, epoll_bits::In, HidrawObserve::Epoll);
    HidrawTraceFallback(key, epoll_bits::In, HidrawObserve::Epoll);
    assert(!HidrawReady(key, 1, HidrawObserve::Epoll));

    uint8_t response[64]{0x12, 0x34, 0x56, 0x78, 0x83, 0, 63, 0x9a};
    HidrawReceive(traced, response);
    EpollSourceSnapshot level{};
    level.ready = HidrawReady(key, 1, HidrawObserve::Epoll);
    assert(level.ready == 1 && HidrawReady(key, 1, HidrawObserve::Poll) == 1);
    assert(EpollEdgeReport(epoll_bits::Edge | epoll_bits::In, false, EpollEdgeMarkFor(level), level) == 1);
    assert(HidrawRead(&opened, address, 64) == 64);

    // The next two bytes in a continuation are payload. The trace must not
    // interpret them as a length or preserve a marker from the payload.
    response[4] = 0;
    response[5] = 0x7a;
    response[6] = 0xbc;
    HidrawReceive(traced, response);
    assert(HidrawRead(&opened, address, 64) == 64);
    response[4] = 0xbb;
    response[5] = 0;
    response[6] = 1;
    HidrawReceive(traced, response);
    assert(HidrawRead(&opened, address, 64) == 64);

    HidrawTraceSnapshot snapshot{};
    assert(HidrawTraceRead(0, snapshot) && snapshot.enabled);
    unsigned initial = 0, continuation = 0, keptAlive = 0, fallback = 0, rescan = 0;
    uint64_t open = 0, previous = 0;
    for (unsigned i = 0; i < snapshot.count; ++i) {
        const auto& record = snapshot.events[i];
        assert(record.endpoint == traced && record.monoUs >= previous);
        previous = record.monoUs;
        if (record.op == HidrawTraceOp::Open) open = record.open;
        assert(open && record.open == open);
        if (record.op == HidrawTraceOp::EpollFallback) ++fallback;
        if (record.op == HidrawTraceOp::EpollRescanReady) ++rescan;
        if (record.op != HidrawTraceOp::Input) continue;
        assert(record.packet.channel == 0x12345678);
        if (record.packet.kind == HidrawPacketKind::Continuation) {
            assert(record.packet.code == 0 && record.packet.length == 0);
            ++continuation;
        } else if (record.packet.code == 0x83) {
            assert(record.packet.length == 63);
            ++initial;
        } else if (record.packet.code == 0xbb) {
            assert(record.packet.length == 1);
            ++keptAlive;
        }
    }
    assert(initial == 1 && continuation == 1 && keptAlive == 1 && fallback == 1 && rescan == 1);
    for (unsigned i = 0; i < HidrawTraceCapacity + 16; ++i) HidrawReceive(traced, response);
    assert(HidrawTraceRead(0, snapshot) && snapshot.total > HidrawTraceCapacity);
    assert(snapshot.events[0].sequence == snapshot.total - HidrawTraceCapacity + 1);
    assert(snapshot.events[0].op == HidrawTraceOp::InputDropped && snapshot.events[0].queued == 16);
    assert(HidrawTraceSet(false));
    const auto total = snapshot.total;
    HidrawDetach(traced);
    HidrawUnref(key);
    assert(HidrawTraceRead(total, snapshot) && !snapshot.enabled && snapshot.count == 0);


    const auto txDevice = HidrawAttachQueued(0x1050, 0x116, desc, sizeof(desc), queueFifo, nullptr);
    HidrawActivate(txDevice);
    assert(HidrawOpen(nullptr, makeStat(published), 0x802) == 0);
    auto firstWriter = opened;
    auto* firstFile = static_cast<HidrawFile*>(firstWriter.handle);
    assert(HidrawOpen(nullptr, makeStat(published), 0x802) == 0);
    auto secondWriter = opened;
    auto* secondFile = static_cast<HidrawFile*>(secondWriter.handle);
    assert(firstFile != secondFile);

    uint8_t tx[65]{0, 0x12, 0x34, 0x56, 0x78, 0x83, 0, 71};
    const auto txAddress = reinterpret_cast<uint64_t>(tx);
    tx[64] = 1;
    assert(HidrawWrite(&firstWriter, txAddress, 65, true) == 65 && sentReports == 1 && firstReport == 1);
    // A successful browser callback can immediately send its continuation
    // while the fake transport still owns the first report.
    tx[5] = 0;
    tx[64] = 2;
    assert(HidrawWrite(&firstWriter, txAddress, 65, true) == 65 && sentReports == 1);
    assert(HidrawReady(secondFile, 4) == 4);
    for (unsigned n = 3; n <= HidrawOutputDepth + 1; ++n) {
        tx[64] = n;
        auto& writer = n % 2 ? firstWriter : secondWriter;
        assert(HidrawWrite(&writer, txAddress, 65, true) == 65);
    }
    assert(HidrawReady(firstFile, 4) == 0);
    assert(HidrawReady(secondFile, 4) == 0);
    tx[64] = 99;
    assert(HidrawWrite(&secondWriter, txAddress, 65, true) == -EAGAIN);
    assert(HidrawWrite(&firstWriter, txAddress, 64, true) == -EINVAL);
    tx[0] = 1;
    assert(HidrawWrite(&firstWriter, txAddress, 65, true) == -EINVAL);
    tx[0] = 0;
    HidrawUnref(firstFile); // Accepted frames remain owned by this endpoint.
    uint8_t next[64]{};
    assert(HidrawRetireOutput(txDevice, true, next) && next[63] == 2 && sentReports == 1);
    assert(HidrawReady(secondFile, 4) == 4);
    tx[64] = HidrawOutputDepth + 2;
    assert(HidrawWrite(&secondWriter, txAddress, 65, true) == 65);
    for (unsigned n = 3; n <= HidrawOutputDepth + 2; ++n)
        assert(HidrawRetireOutput(txDevice, true, next) && next[63] == n);
    assert(!HidrawRetireOutput(txDevice, true, next));
    assert(!HidrawRetireOutput(txDevice, true, next));

    assert(HidrawWrite(&secondWriter, txAddress, 65, true) == 65 && sentReports == 2);
    assert(HidrawWrite(&secondWriter, txAddress, 65, true) == 65);
    next[63] = 0xaa;
    assert(!HidrawRetireOutput(txDevice, false, next) && next[63] == 0xaa);
    assert(HidrawReady(secondFile, 5) == 24);
    assert(HidrawWrite(&secondWriter, txAddress, 65, true) == -ENODEV);
    HidrawDetach(txDevice);
    HidrawUnref(secondFile);

    const auto rebound = HidrawAttachQueued(0x1050, 0x116, desc, sizeof(desc), queueFifo, nullptr);
    HidrawActivate(rebound);
    assert(rebound != txDevice && HidrawOpen(nullptr, makeStat(published), 0x802) == 0);
    assert(HidrawWrite(&opened, txAddress, 65, true) == 65 && sentReports == 3 && submitted == rebound);
    tx[64] = 7;
    assert(HidrawWrite(&opened, txAddress, 65, true) == 65);
    assert(!HidrawRetireOutput(txDevice, true, next) && next[63] == 0xaa);
    assert(HidrawRetireOutput(rebound, true, next) && next[63] == 7);
    assert(HidrawWrite(&opened, txAddress, 65, true) == 65);
    HidrawTransportFailed(rebound); // The driver's timeout takes the same terminal path.
    assert(!HidrawRetireOutput(rebound, true, next));
    assert(HidrawWrite(&opened, txAddress, 65, true) == -ENODEV);
    HidrawDetach(rebound);
    HidrawUnref(static_cast<HidrawFile*>(opened.handle));

}
