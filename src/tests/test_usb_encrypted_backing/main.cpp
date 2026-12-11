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
} // namespace

int main()
{
    TestSelection();
    TestEncryptedRead();
}
