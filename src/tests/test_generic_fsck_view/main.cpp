#include <cassert>
#include <cstdlib>
#include <cstring>
#include "device.h"
#include "process.h"
#include "usb_system_fsck.h"
#include "vfs.h"

using namespace brook;
namespace {
Process owner{}, replacement{};
Process* current = nullptr;
Device* target = nullptr;
bool pinned = false;
unsigned writes = 0, flushes = 0, logs = 0;
int Read(Device*, uint64_t offset, void* out, uint64_t bytes) {
    assert(offset <= 4096 && bytes <= 4096 - offset);
    std::memset(out, 7, bytes);
    return int(bytes);
}
Device* cryptDevice = nullptr;
unsigned cryptWrites = 0;
int Write(Device* device, uint64_t, const void*, uint64_t bytes) {
    if (device == cryptDevice) { ++cryptWrites; return int(bytes); }
    ++writes; return -5;
}
}

namespace brook {
Process* ProcessCurrent() { return current; }
CredentialIds ProcessReadIds(Process* process, bool) { return {process->uid, process->euid, process->suid}; }
bool DeviceIsRegistered(Device* device) { return target == device || (cryptDevice && device == cryptDevice); }
bool DeviceGenericBootCheckView(Device* device) { return pinned && device == target; }
int DeviceWrite(Device* dev, uint64_t offset, const void* data, uint64_t size) {
    return Write(dev, offset, data, size);
}
int DeviceFlush(Device*) { ++flushes; return 0; }
extern "C" void* kmalloc(uint64_t bytes) { return std::malloc(bytes); }
extern "C" void kfree(void* pointer) { std::free(pointer); }
void KLog(const char*, ...) { ++logs; }
}

int main() {
    BlockDeviceOps callbacks{Read, Write, nullptr, nullptr,
        [](Device*) -> uint64_t { return 8; }, [](Device*) -> uint32_t { return 512; }};
    Device data{reinterpret_cast<const DeviceOps*>(&callbacks), "test-data", DeviceType::Block, nullptr};
    target = &data;
    owner.pid = owner.tgid = replacement.pid = replacement.tgid = 42;
    owner.incarnation = 10;
    replacement.incarnation = 11;
    current = &owner;
    constexpr auto readOnly = BootFsckAccess::GenericReadOnly;
    assert(!UsbSystemFsckSessionBegin(&data, &owner, readOnly));
    pinned = true;
    assert(UsbSystemFsckSessionBegin(&data, &owner, readOnly));
    int error = 0;
    assert(!UsbSystemFsckOpenLinux(0, &error));
    assert(!UsbSystemFsckOpenLinux(2, &error, readOnly));
    current = &replacement;
    assert(!UsbSystemFsckOpenLinux(0, &error, readOnly));
    current = &owner;
    auto* view = UsbSystemFsckOpenLinux(0, &error, readOnly);
    assert(view && !error && view->ops->deny_mapping);
    uint64_t offset = 4095;
    char buffer[2]{};
    assert(view->ops->read(view, buffer, sizeof(buffer), &offset) == 1 && buffer[0] == 7 && offset == 4096);
    offset = 0;
    assert(view->ops->write(view, buffer, sizeof(buffer), &offset) == -9 && !offset && !writes);
    assert(view->ops->fsync(view) == 0 && !flushes);
    UsbSystemFsckCapture(&replacement, "no", 2);
    UsbSystemFsckCapture(&owner, "ok", 2);
    assert(logs == 1);
    current = &replacement;
    assert(view->ops->read(view, buffer, sizeof(buffer), &offset) == -13);
    current = &owner;
    assert(!UsbSystemFsckSessionEnd()); // outstanding descriptor must prevent mount
    assert(view->ops->read(view, buffer, sizeof(buffer), &offset) == -13);
    view->ops->close(view);
    kfree(view);
    assert(UsbSystemFsckSessionEnd());
    assert(!UsbSystemFsckSessionBegin(&data, &owner, readOnly));

    // 13 Dec: the encrypted volume's check is a second, independent one-shot
    // session (writable, flushes), usable after the first has ended.
    constexpr auto crypt = BootFsckAccess::CryptRepair;
    Device cryptData{reinterpret_cast<const DeviceOps*>(&callbacks), "crypt0", DeviceType::Block, nullptr};
    cryptDevice = &cryptData;
    Process checker{};
    checker.pid = checker.tgid = 77;
    checker.incarnation = 3;
    current = &checker;
    assert(!UsbSystemFsckOpenLinux(2, &error, crypt));
    assert(UsbSystemFsckSessionBegin(&cryptData, &checker, crypt));
    assert(!UsbSystemFsckOpenLinux(2, &error, readOnly));           // the ended session stays closed
    assert(!UsbSystemFsckOpenLinux(2, &error));                     // BROOK_SYSTEM view never opens here
    auto* writable = UsbSystemFsckOpenLinux(2, &error, crypt);
    assert(writable && !error);
    assert(!UsbSystemFsckOpenLinux(2, &error, crypt));              // one writer
    offset = 0;
    assert(writable->ops->write(writable, buffer, sizeof(buffer), &offset) == 2 && cryptWrites == 1 && !writes);
    const unsigned before = flushes;
    assert(writable->ops->fsync(writable) == 0 && flushes == before + 1);
    UsbSystemFsckCapture(&checker, "crypt", 5);
    uint32_t length = 0;
    bool truncated = true;
    assert(!std::strcmp(UsbSystemFsckTranscriptText(&length, &truncated, crypt), "crypt") && length == 5 && !truncated);
    current = &owner;
    assert(writable->ops->read(writable, buffer, sizeof(buffer), &offset) == -13);
    current = &checker;
    writable->ops->close(writable);
    kfree(writable);
    assert(UsbSystemFsckSessionEnd(crypt));
    assert(!UsbSystemFsckSessionBegin(&cryptData, &checker, crypt));
}
