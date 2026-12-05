#include <cassert>
#include <cstdio>
#include <string>
#include "klog.h"
#include "serial_shutdown_wait.h"
#include "vfs.h"

namespace {
brook::Vnode logFile{};
unsigned writes = 0, syncs = 0, closes = 0, remote = 0;
std::string serial, overlay;

void TestKLog()
{
    using namespace brook;
    KLog("before file init");
    assert(serial.empty());
    assert(KLogInit());
    KLogSetRemoteStream(true);
    KLogCat(LogCat::Vfs, LogLevel::Info, "before fence");
    assert(writes == 2 && syncs == 1 && remote == 1);
    assert(serial.find("[17] INFO/vfs: before fence\n") != std::string::npos);
    assert(overlay.empty());

    KLogStopFileWrites();
    KLog("generic-storage: clean shutdown receipt=%u", 1u);
    KLogCat(LogCat::Vfs, LogLevel::Info, "after fence");
    KLogCatConsole(LogCat::Vfs, LogLevel::Info, "after fence console");
    KLogCat(LogCat::Vfs, LogLevel::Debug, "filtered");
    KLogSync();
    KLogClose();
    KLog("without file");
    assert(writes == 2 && syncs == 1 && remote == 1 && closes == 1);
    const char stopped[] =
        "[17] generic-storage: clean shutdown receipt=1\n"
        "[17] INFO/vfs: after fence\n"
        "[17] INFO/vfs: after fence console\n"
        "[17] without file\n";
    assert(overlay == stopped);
    assert(serial.substr(serial.find(stopped)) == stopped);
}

struct Poll {
    uint64_t written = 0;
    uint8_t status = 0;
    bool panic = false, expired = false;
};
struct Port {
    const Poll* samples;
    uint32_t count, read = 0, sleeps = 0;
    uint64_t lost = 0;
    bool readCursor = false;
    bool panic() const { assert(read < count); return samples[read].panic; }
    void progress() const {}
    uint64_t written() { assert(!readCursor); readCursor = true; return samples[read].written; }
    uint8_t status() { assert(readCursor); return samples[read].status; }
    bool expired() const { return samples[read].expired; }
    uint64_t droppedThrough() const { return lost; }
    void pause() { readCursor = false; ++sleeps; ++read; }
};

void TestDrain()
{
    using brook::SerialAwaitDrain;
    const Poll draining[] = {{40, 0x60}, {42, 0x20}, {43, 0x60}};
    Port finished{draining, 3};
    assert(SerialAwaitDrain(finished, 42, 40, 3) && finished.sleeps == 2);
    Port overwritten{draining, 3}; overwritten.lost = 41;
    assert(!SerialAwaitDrain(overwritten, 42, 40, 3) && overwritten.sleeps == 2);
    Port oldOverflow{draining, 3}; oldOverflow.lost = 39;
    assert(SerialAwaitDrain(oldOverflow, 42, 40, 3));

    const Poll unavailable[] = {{42, 0xff}};
    Port absent{unavailable, 1};
    assert(!SerialAwaitDrain(absent, 42, 40, 1) && absent.sleeps == 0);
    const Poll panicked[] = {{42, 0x60, true}};
    Port panic{panicked, 1};
    assert(!SerialAwaitDrain(panic, 42, 40, 1) && !panic.readCursor);

    const Poll stalled[] = {{40, 0x20}, {40, 0x20}};
    Port bounded{stalled, 2};
    assert(!SerialAwaitDrain(bounded, 42, 40, 2) && bounded.sleeps == 2);
    const Poll deadlined[] = {{40, 0x20, false, true}};
    Port deadline{deadlined, 1};
    assert(!SerialAwaitDrain(deadline, 42, 40, 1) && deadline.sleeps == 0);
}
// No timer callback drives this UART. Only the foreground shutdown poll
// can move its cursor. Model a one-byte UART so CR/LF straddles two FIFOs.
void TestForegroundDrainWithoutTimer()
{
    struct QueuePort {
        char ring[8] = {'a', '\n', 'b', 'x'};
        uint64_t cursor = 0;
        bool pendingLf = false;
        bool transmitterBusy = false;
        unsigned polls = 0;
        std::string wire;

        bool panic() const { return false; }
        uint64_t written() const { return cursor; }
        uint64_t droppedThrough() const { return 0; }
        void progress() {
            if (transmitterBusy) return;
            uint8_t byte{};
            const unsigned count = brook::SerialStageFifo(ring, 7, cursor, 3, pendingLf, &byte, 1);
            if (count) {
                wire.push_back(static_cast<char>(byte));
                transmitterBusy = true;
            }
        }
        uint8_t status() const { return transmitterBusy ? 0x20 : 0x60; }
        bool expired() const { return false; }
        void pause() { transmitterBusy = false; ++polls; }
    } port;

    assert(!brook::SerialAwaitDrain(port, 3, 0, 2));
    assert(port.wire == "a\r" && port.cursor == 1 && port.pendingLf);
    assert(brook::SerialAwaitDrain(port, 3, 0, 3));
    assert(port.wire == "a\r\nb" && port.cursor == 3);
    assert(!port.pendingLf && !port.transmitterBusy && port.polls == 4);
}

} // namespace

namespace brook {
extern "C" void SerialPuts(const char* text) { serial += text; }
void DebugOverlayPuts(const char* text) { overlay += text; }
bool DebugChannelConnected() { return true; }
void DebugChannelSend(const char*) { ++remote; }
uint64_t ApicTickCount() { return 17; }
extern "C" Vnode* VfsOpen(const char*, int) { return &logFile; }
extern "C" int VfsWrite(Vnode* node, const void*, uint64_t size, uint64_t* offset)
{
    assert(node == &logFile);
    ++writes; *offset += size;
    return static_cast<int>(size);
}
int VfsSync(Vnode* node) { assert(node == &logFile); ++syncs; return 0; }
extern "C" void VfsClose(Vnode* node) { assert(node == &logFile); ++closes; }
} // namespace brook

int main()
{
    TestKLog();
    TestDrain();
    TestForegroundDrainWithoutTimer();
    std::puts("SHUTDOWN SERIAL PASS KLog cutoff/foreground FIFO/CRLF/watermark/TEMT/overwrite/panic/timeout");
}
