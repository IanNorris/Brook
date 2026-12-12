#include "boot_volume_key.h"

#include <cassert>
#include <cstddef>
#include <cstring>

using namespace brook;

namespace {
constexpr uint64_t KeyPage = 16 * BootVolumeKeyPageBytes + BootVolumeKeyMinimum;

struct Fixture {
    BootProtocol boot{};
    MemoryDescriptor map[4]{};
    alignas(BootVolumeKeyPageBytes) uint8_t page[BootVolumeKeyPageBytes]{};
    unsigned mapCalls = 0;
    bool mapped = true;

    Fixture() {
        boot.magic = BootProtocolMagic;
        boot.version = BootProtocolVersion;
        boot.extensions = BootExtensionTimingMagic;
        boot.timing.flags = BootTimingVolumeKey;
        boot.memoryMap = map;
        boot.memoryMapCount = 4;
        boot.volumeKey = {KeyPage, BootVolumeKeyPageBytes, 0};
        boot.kernelPhysBase = 0x400000;
        boot.kernelPhysPages = 16;
        boot.initrdPhysBase = 0x800000;
        boot.initrdSize = 4097;
        map[0] = {BootVolumeKeyMinimum, 16, MemoryType::Free, 0};
        map[1] = {KeyPage, 1, MemoryType::Reserved, BootMemoryVolumeKey};
        map[2] = {KeyPage + BootVolumeKeyPageBytes, 16, MemoryType::BootData, 0};
        map[3] = {0x400000, 16, MemoryType::Kernel, 0};
        auto& r = Record();
        r.magic = BootVolumeKeyMagic;
        r.version = BootVolumeKeyVersion;
        r.bytes = sizeof r;
        r.partitionNumber = 3;
        r.firstLba = 4096;
        r.sectors = 8192;
        r.diskGuid[0] = 1;
        r.partitionGuid[0] = 2;
        r.volumeUuid[0] = 3;
        std::memset(r.vmk, 0xa5, sizeof r.vmk);
    }

    BootVolumeKeyRecord& Record() { return *reinterpret_cast<BootVolumeKeyRecord*>(page); }

    BootVolumeKeyCapture Capture(BootVolumeKeyInbox& inbox, bool retain = true) {
        return inbox.Capture(&boot, retain, [&](uint64_t address) -> uint8_t* {
            ++mapCalls;
            assert(address == KeyPage);
            return mapped ? page : nullptr;
        });
    }

    BootVolumeKeyIdentity Identity() {
        const auto& r = Record();
        BootVolumeKeyIdentity out{r.partitionNumber, r.firstLba, r.sectors, {}, {}, {}};
        std::memcpy(out.diskGuid, r.diskGuid, sizeof out.diskGuid);
        std::memcpy(out.partitionGuid, r.partitionGuid, sizeof out.partitionGuid);
        std::memcpy(out.volumeUuid, r.volumeUuid, sizeof out.volumeUuid);
        return out;
    }
};

void TestSingleConsume()
{
    Fixture f;
    const auto expected = f.Identity();
    BootVolumeKeyInbox inbox;
    assert(f.Capture(inbox) == BootVolumeKeyCapture::Pending);
    assert(inbox.Managed() && inbox.Pending() && f.mapCalls == 1);
    assert(!BootVolumeNonzero(f.page, sizeof f.page));
    uint8_t key[32]{};
    for (unsigned field = 0; field < 6; ++field) {
        auto wrong = expected;
        switch (field) {
        case 0: ++wrong.partitionNumber; break;
        case 1: ++wrong.firstLba; break;
        case 2: --wrong.sectors; break;
        case 3: ++wrong.diskGuid[0]; break;
        case 4: ++wrong.partitionGuid[0]; break;
        case 5: ++wrong.volumeUuid[0]; break;
        }
        assert(!inbox.Take(wrong, key) && inbox.Pending() && !BootVolumeNonzero(key, sizeof key));
    }
    assert(inbox.Take(expected, key));
    for (uint8_t b : key) assert(b == 0xa5);
    assert(!inbox.Pending() && !inbox.Take(expected, key));
    assert(f.Capture(inbox) == BootVolumeKeyCapture::Refused && f.mapCalls == 1);
    BootVolumeWipe(key, sizeof key);

    Fixture available;
    BootVolumeKeyInbox unused;
    const auto other = available.Identity();
    assert(available.Capture(unused) == BootVolumeKeyCapture::Pending);
    unused.Discard();
    assert(!unused.Take(other, key) && !BootVolumeNonzero(key, sizeof key));
}

void TestRejectedOwnership()
{
    for (unsigned failure = 0; failure < 10; ++failure) {
        Fixture f;
        switch (failure) {
        case 0: f.map[1]._reserved |= BootMemoryEfiRuntime; break;
        case 1: f.map[1].type = MemoryType::BootData; break;
        case 2: f.map[1].pageCount = 2; break;
        case 3: f.map[1].physicalStart = BootVolumeKeyMinimum - BootVolumeKeyPageBytes; break;
        case 4: f.map[1].physicalStart = BootVolumeKeyLimit; break;
        case 5: f.map[1].physicalStart++; break;
        case 6: f.map[2].physicalStart = KeyPage; break;
        case 7: f.map[2].pageCount = UINT64_MAX; break;
        case 8: f.map[2]._reserved = BootMemoryVolumeKey; break;
        case 9: f.boot.initrdPhysBase = KeyPage + BootVolumeKeyPageBytes - 1; break;
        }
        BootVolumeKeyInbox inbox;
        assert(f.Capture(inbox) == BootVolumeKeyCapture::Refused);
        assert(inbox.Managed() && !inbox.Pending() && f.mapCalls == 0);
        assert(f.Record().vmk[0] == 0xa5); // do not touch memory with unproven ownership
    }

    Fixture f;
    f.mapped = false;
    BootVolumeKeyInbox inbox;
    assert(f.Capture(inbox) == BootVolumeKeyCapture::Refused);
    assert(f.mapCalls == 1 && !inbox.Pending() && f.Record().vmk[0] == 0xa5);
}

void TestDiscardPaths()
{
    for (unsigned failure = 0; failure < 10; ++failure) {
        Fixture f;
        bool retain = true;
        switch (failure) {
        case 0: f.boot.timing.flags = 0; break;
        case 1: retain = false; break;
        case 2: f.boot.volumeKey.reserved = 1; break;
        case 3: f.boot.volumeKey.pageBytes = 4095; break;
        case 4: f.boot.volumeKey.physical += BootVolumeKeyPageBytes; break;
        case 5: ++f.Record().version; break;
        case 6: --f.Record().bytes; break;
        case 7: f.Record().firstLba = UINT64_MAX; break;
        case 8: f.Record().diskGuid[0] = 0; break;
        case 9: f.page[sizeof(BootVolumeKeyRecord)] = 1; break;
        }
        BootVolumeKeyInbox inbox;
        assert(f.Capture(inbox, retain) == (failure <= 1 ? BootVolumeKeyCapture::Discarded
                                                        : BootVolumeKeyCapture::Refused));
        assert(f.mapCalls == 1 && !inbox.Pending() && !BootVolumeNonzero(f.page, sizeof f.page));
    }
}

void TestLegacy()
{
    Fixture f;
    // Model the short prefix of an installed loader without appended timing
    // bytes or a volume pointer. The consumer must never read past it.
    alignas(BootProtocol) uint8_t old[BootProtocolV5Size];
    f.boot.extensions = 0;
    f.boot.memoryMapCount = 1;
    std::memcpy(old, &f.boot, sizeof old);
    BootVolumeKeyInbox inbox;
    assert(inbox.Capture(reinterpret_cast<const BootProtocol*>(old), true,
                         [](uint64_t) -> uint8_t* { assert(false); return nullptr; }) ==
           BootVolumeKeyCapture::Absent);
    assert(!inbox.Managed() && !inbox.Pending());
}
} // namespace

int main()
{
    TestLegacy();
    TestRejectedOwnership();
    TestDiscardPaths();
    TestSingleConsume();
}
