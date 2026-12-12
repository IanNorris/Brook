#include "usb_encrypted_backing.h"
#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/crypt_prims.h"

#include <cassert>
#include <cstring>
#include <memory>
#include <vector>

using namespace brook;

namespace {
constexpr uint64_t First = 512;
constexpr uint64_t Sectors = 1024;
constexpr uint8_t Key[32] = {9, 8, 7};
constexpr uint8_t Uuid[16] = {6, 5, 4};
constexpr uint64_t DataOffset = BRKVOL_COPY_BYTES * 2;

struct Fixture {
    alignas(4096) uint8_t page[4096]{};
    MemoryDescriptor memory{BootVolumeKeyMinimum, 1, MemoryType::Reserved, BootMemoryVolumeKey};
    BootProtocol boot{};
    StrictGptHeader gpt{};
    uint8_t entries[4 * 128]{};
    BootVolumeKeyInbox inbox;

    Fixture(uint32_t entry = 3) {
        boot.magic = BootProtocolMagic;
        boot.version = BootProtocolVersion;
        boot.extensions = BootExtensionTimingMagic;
        boot.timing.flags = BootTimingVolumeKey;
        boot.memoryMap = &memory;
        boot.memoryMapCount = 1;
        boot.volumeKey = {BootVolumeKeyMinimum, BootVolumeKeyPageBytes, 0};
        auto& record = *reinterpret_cast<BootVolumeKeyRecord*>(page);
        record.magic = BootVolumeKeyMagic;
        record.version = BootVolumeKeyVersion;
        record.bytes = sizeof record;
        record.partitionNumber = entry;
        record.firstLba = First;
        record.sectors = Sectors;
        record.diskGuid[0] = 1;
        record.partitionGuid[0] = 2;
        std::memcpy(record.volumeUuid, Uuid, sizeof Uuid);
        std::memcpy(record.vmk, Key, sizeof Key);
        assert(inbox.Capture(&boot, true, [&](uint64_t) { return page; }) == BootVolumeKeyCapture::Pending);
        gpt.count = 4;
        gpt.entrySize = 128;
        gpt.diskGuid[0] = 1;
        MatchRow(entry);
    }

    void MatchRow(unsigned slot) {
        uint8_t* row = entries + (slot - 1) * 128;
        row[0] = 3;
        row[16] = 2;
        const uint64_t end = First + Sectors - 1;
        for (unsigned b = 0; b < 8; ++b) {
            row[32 + b] = uint8_t(First >> (8 * b));
            row[40 + b] = uint8_t(end >> (8 * b));
        }
    }

    BootVolumeKeyIdentity Find() const { return UsbEncryptedPartition(gpt, entries, inbox); }
};

struct Disk {
    unsigned reads = 0, writes = 0, controls = 0;
    int fenced = 0, readOnly = 1;
    uint32_t blockSize = 512;
    uint64_t blocks = 2048;
    std::vector<uint8_t> bytes = std::vector<uint8_t>(blocks * blockSize);

    static int Read(Device* d, uint64_t at, void* out, uint64_t n) {
        auto& self = *static_cast<Disk*>(d->priv);
        ++self.reads;
        assert(at >= First * 512 && at <= (First + Sectors) * 512);
        assert(n <= (First + Sectors) * 512 - at);
        std::memcpy(out, self.bytes.data() + at, n);
        return int(n);
    }
    static int Write(Device* d, uint64_t, const void*, uint64_t) {
        ++static_cast<Disk*>(d->priv)->writes;
        return -5;
    }
    static int Control(Device* d, uint32_t op, void*) {
        auto& self = *static_cast<Disk*>(d->priv);
        if (op == DEVICE_IOCTL_READ_ONLY) return self.readOnly;
        if (op == DEVICE_IOCTL_WRITE_FENCED) return self.fenced;
        ++self.controls;
        return -95;
    }
    static uint64_t Blocks(Device* d) { return static_cast<Disk*>(d->priv)->blocks; }
    static uint32_t BlockSize(Device* d) { return static_cast<Disk*>(d->priv)->blockSize; }
    inline static const BlockDeviceOps ops{Read, Write, Control, nullptr, Blocks, BlockSize};
    Device dev{reinterpret_cast<const DeviceOps*>(&ops), "usb1", DeviceType::Block, this};
};

void TestSelection()
{
    const UsbSystemTransportPolicy uas{1, true, UsbSystemTransport::Uas};
    assert(UsbEncryptedTransportAllowed(0, uas, true, false));
    assert(!UsbEncryptedTransportAllowed(-95, uas, true, false));
    assert(!UsbEncryptedTransportAllowed(0, uas, true, true)); // repair pending
    assert(!UsbEncryptedTransportAllowed(0, {1, true, UsbSystemTransport::Bot}, true, false));
    assert(!UsbEncryptedTransportAllowed(0, {1, true, UsbSystemTransport::Unknown}, true, false));
    assert(!UsbEncryptedTransportAllowed(0, {1, false, UsbSystemTransport::Uas}, true, false));
    assert(!UsbEncryptedTransportAllowed(0, {2, true, UsbSystemTransport::Uas}, true, false));
    assert(!UsbEncryptedTransportAllowed(0, uas, false, false)); // image default alone is insufficient
    for (const auto& policy : {uas, UsbSystemTransportPolicy{1, true, UsbSystemTransport::Bot}}) {
        Fixture refused;
        {
            UsbEncryptedBootKeyGuard guard{refused.inbox};
            const bool repair = policy.observed == UsbSystemTransport::Uas;
            assert(refused.inbox.Pending() && !UsbEncryptedTransportAllowed(0, policy, true, repair));
        }
        assert(!refused.inbox.Pending() && !refused.Find().partitionNumber);
    }
    Fixture missingConfig;
    DiscardUnmanagedStickVolumeKey(missingConfig.inbox, true, false);
    assert(!missingConfig.inbox.Pending() && !missingConfig.Find().partitionNumber);
    Fixture ordinary;
    DiscardUnmanagedStickVolumeKey(ordinary.inbox, false, false);
    assert(ordinary.inbox.Pending()); // ordinary non-stick paths are unaffected

    Fixture esp(1);
    Fixture system(2);
    assert(!esp.Find().partitionNumber && !system.Find().partitionNumber);
    Fixture f;
    assert(f.Find().partitionNumber == 3);
    auto* row = f.entries + 2 * 128;
    ++f.gpt.diskGuid[0];
    assert(!f.Find().partitionNumber); // same extent and GUID on a different GPT disk
    --f.gpt.diskGuid[0];
    ++row[16];
    assert(!f.Find().partitionNumber);
    --row[16];
    ++row[32];
    assert(!f.Find().partitionNumber); // same unique ID at a different LBA
    --row[32];
    ++row[40];
    assert(!f.Find().partitionNumber); // same base with different length
    --row[40];
    f.MatchRow(4);
    row[0] = 0;
    assert(!f.Find().partitionNumber); // same tuple at an unconfigured GPT index
    row[0] = 3;
    assert(f.Find().partitionNumber == 3);

    const uint8_t efi[] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0,0xa0,0xc9,0x3e,0xc9,0x3b};
    std::memcpy(row, efi, sizeof efi);
    assert(!f.Find().partitionNumber); // never admit an ESP as data
}

void TestEncryptedRead()
{
    Fixture f;
    Disk disk;
    UsbEncryptedBacking backing;
    const auto identity = f.Find();
    assert(identity.partitionNumber == 3);
    assert(!backing.Bind(&disk.dev, identity, false)); // no mount during failed or pending boot
    disk.fenced = 1;
    assert(!backing.Bind(&disk.dev, identity, true));
    disk.fenced = 0;
    disk.readOnly = 0;
    assert(!backing.Bind(&disk.dev, identity, true));
    disk.readOnly = 1;
    disk.blockSize = 4096;
    assert(!backing.Bind(&disk.dev, identity, true));
    disk.blockSize = 512;
    disk.blocks = First + Sectors - 1;
    assert(!backing.Bind(&disk.dev, identity, true));
    disk.blocks++;
    Device* device = backing.Bind(&disk.dev, identity, true);
    assert(device && DeviceBlockCount(device) == Sectors && DeviceBlockSize(device) == 512);
    assert(!backing.Bind(&disk.dev, identity, true)); // immutable once admitted

    auto header = std::make_unique<brkvol_header>();
    assert(brkvol_init_header(header.get(), Uuid, DataOffset, BRKVOL_UNIT) == BRKVOL_OK);
    header->seqno = 1;
    brkvol_seal_copy(header.get(), Key);
    auto* partition = disk.bytes.data() + First * 512;
    std::memcpy(partition, header->raw, BRKVOL_COPY_BYTES);
    std::memcpy(partition + BRKVOL_COPY_BYTES, header->raw, BRKVOL_COPY_BYTES);

    uint8_t original[BRKVOL_UNIT]{}, derived[64];
    constexpr char sample[] = "bounded encrypted USB read";
    std::memcpy(original, sample, sizeof sample);
    std::memcpy(partition + DataOffset, original, sizeof original);
    assert(brkvol_xts_key(Key, header.get(), header->epoch, derived) == BRKVOL_OK);
    brook_xts xts{};
    assert(brook_xts_init(&xts, derived));
    brook_xts_encrypt(&xts, 0, partition + DataOffset, BRKVOL_UNIT);
    assert(std::memcmp(partition + DataOffset, original, sizeof original) != 0);

    std::vector<uint8_t> copies(2 * BRKVOL_COPY_BYTES);
    assert(device->ops->read(device, 0, copies.data(), copies.size()) == int(copies.size()));
    auto recovered = std::make_unique<brkvol_header>();
    assert(brkvol_select(copies.data(), copies.data() + BRKVOL_COPY_BYTES, recovered.get(), nullptr) == BRKVOL_OK);
    uint8_t vmk[32]{};
    auto candidate = identity;
    candidate.volumeUuid[0] = Uuid[0];
    assert(!f.inbox.Take(candidate, vmk)); // incomplete volume UUID
    std::memcpy(candidate.volumeUuid, recovered->uuid, sizeof candidate.volumeUuid);
    assert(f.inbox.Take(candidate, vmk) && !f.inbox.Pending());
    assert(brkvol_mac_ok(recovered.get(), vmk));
    assert(brkvol_xts_key(vmk, recovered.get(), recovered->epoch, derived) == BRKVOL_OK);
    assert(brook_xts_init(&xts, derived));
    uint8_t found[BRKVOL_UNIT];
    assert(device->ops->read(device, recovered->data_offset, found, sizeof found) == int(sizeof found));
    brook_xts_decrypt(&xts, 0, found, sizeof found);
    assert(std::memcmp(found, original, sizeof found) == 0);
    assert(!f.inbox.Take(candidate, vmk));

    assert(device->ops->read(device, Sectors * 512 - 1, found, 2) == -22);
    assert(device->ops->read(device, ~uint64_t{0}, found, 2) == -22);
    assert(device->ops->read(device, Sectors * 512, nullptr, 0) == 0);
    assert(device->ops->write(device, 0, found, sizeof found) == -30);
    assert(device->ops->ioctl(device, DEVICE_IOCTL_USB_READ_DMA, nullptr) == -95);
    assert(device->ops->ioctl(device, DEVICE_IOCTL_USB_SYSTEM_WINDOW, nullptr) == -95);
    assert(device->ops->ioctl(device, DEVICE_IOCTL_FLUSH, nullptr) == 0);
    disk.fenced = 1;
    assert(device->ops->read(device, 0, found, sizeof found) == -5);
    assert(disk.reads == 2 && !disk.writes && !disk.controls);
}
// 12 Dec owner receipt path: exact entry, unique GUID, extent and type.
void TestTargetCheck()
{
    Fixture f;
    auto* row = f.entries + 2 * 128;
    std::memcpy(row, UsbBasicDataType, 16);
    UsbEncryptedTarget t{};
    t.partitionNumber = 3;
    t.firstLba = First;
    t.sectors = Sectors;
    t.partitionGuid[0] = 2;
    t.requireBasicData = true;
    const DeviceWriteWindow protect[] = {{0, First * 512}, {(First + Sectors) * 512, 4096}};
    using C = UsbEncryptedTargetCheck;
    auto check = [&](const UsbEncryptedTarget& target, uint64_t disk = 4096) {
        return UsbEncryptedCheckTarget(f.gpt, f.entries, disk, target, protect, 2);
    };
    assert(check(t) == C::Ok);
    auto u = t; u.partitionNumber = 2; assert(check(u) == C::BadRequest);   // never P1/P2
    u = t; u.partitionNumber = 5; assert(check(u) == C::BadRequest);        // past gpt.count
    u = t; u.partitionNumber = 4; assert(check(u) == C::NoEntry);
    u = t; std::memset(u.partitionGuid, 0, 16); assert(check(u) == C::BadRequest); // GUID is mandatory
    u = t; u.partitionGuid[0] = 7; assert(check(u) == C::Guid);
    u = t; u.diskGuid[0] = 9; assert(check(u) == C::Disk);
    u = t; u.diskGuid[0] = 1; assert(check(u) == C::Ok);
    u = t; ++u.firstLba; assert(check(u) == C::Extent);
    u = t; --u.sectors; assert(check(u) == C::Extent);
    u = t; ++u.sectors; assert(check(u) == C::Extent);
    assert(check(t, First + Sectors - 1) == C::Bounds);
    const DeviceWriteWindow overlapping[] = {{(First + Sectors - 1) * 512, 512}};
    assert(UsbEncryptedCheckTarget(f.gpt, f.entries, 4096, t, overlapping, 1) == C::Overlap);
    std::memcpy(row, UsbLinuxDataType, 16);
    assert(check(t) == C::Type);                     // owner path: Basic Data only
    u = t; u.requireBasicData = false; assert(check(u) == C::Ok);
    const uint8_t efi[] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0,0xa0,0xc9,0x3e,0xc9,0x3b};
    std::memcpy(row, efi, 16);
    assert(check(u) == C::Type);                     // never an ESP
}

struct Recorder {
    static inline std::vector<std::pair<uint64_t, uint64_t>> writes, unmaps;
    static inline Device* owner = nullptr;
    static inline unsigned flushes = 0;
    static int Write(Device*, Device* o, uint64_t at, const void*, uint64_t n)
    {
        assert(o == owner);
        writes.push_back({at, n});
        return int(n);
    }
    static int Unmap(Device*, Device* o, UsbUnmapBatch& batch)
    {
        assert(o == owner);
        for (uint32_t i = 0; i < batch.count; ++i) unmaps.push_back({batch.ranges[i].start, batch.ranges[i].length});
        return 0;
    }
    static int Flush(Device*) { ++flushes; return 0; }
};

void TestWritableView()
{
    Fixture f;
    Disk disk;
    UsbEncryptedBacking backing;
    Device* view = backing.Bind(&disk.dev, f.Find(), true);
    assert(view);
    uint8_t data[1024]{};
    assert(view->ops->ioctl(view, DEVICE_IOCTL_READ_ONLY, nullptr) == 1);
    assert(view->ops->write(view, 0, data, 512) == -30);
    DeviceWriteWindow range{0, 4096};
    UsbUnmapBatch batch{&range, 1};
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_UNMAP, &batch) == -95);
    assert(!backing.EnableWrites({nullptr, nullptr, Recorder::Flush}));
    Recorder::owner = view;
    assert(backing.EnableWrites({Recorder::Write, Recorder::Unmap, Recorder::Flush}));
    assert(!backing.EnableWrites({Recorder::Write, Recorder::Unmap, Recorder::Flush})); // once
    assert(view->ops->ioctl(view, DEVICE_IOCTL_READ_ONLY, nullptr) == 0);
    assert(view->ops->write(view, 512, data, 1024) == 1024);
    assert(view->ops->write(view, Sectors * 512 - 512, data, 1024) == -22); // past the extent end
    assert(view->ops->write(view, ~uint64_t{0} - 10, data, 512) == -22);
    assert(Recorder::writes.size() == 1 && Recorder::writes[0].first == (First + 1) * 512);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_UNMAP, &batch) == 0);
    assert(Recorder::unmaps.size() == 1 && Recorder::unmaps[0].first == First * 512 &&
           Recorder::unmaps[0].second == 4096);
    range = {Sectors * 512 - 512, 1024};
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_UNMAP, &batch) == -22);
    range = {100, 512};
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_UNMAP, &batch) == -22);  // unaligned
    assert(view->ops->ioctl(view, DEVICE_IOCTL_FLUSH, nullptr) == 0 && Recorder::flushes == 1);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_SYSTEM_WINDOW, nullptr) == -95);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_ENCRYPTED_WINDOW, nullptr) == -95);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_READ_DMA, nullptr) == -95);
    disk.fenced = 1;
    assert(view->ops->write(view, 0, data, 512) == -5);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_FLUSH, nullptr) == -5);
    assert(view->ops->ioctl(view, DEVICE_IOCTL_USB_UNMAP, &batch) == -22);
    assert(Recorder::writes.size() == 1 && Recorder::unmaps.size() == 1 && !disk.writes);
}
} // namespace

int main()
{
    TestSelection();
    TestEncryptedRead();
    TestTargetCheck();
    TestWritableView();
}
