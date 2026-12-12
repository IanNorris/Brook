#pragma once

#include "boot_volume_key.h"
#include "device.h"
#include "usb_system_layout.h"

namespace brook {

inline bool UsbEncryptedTransportAllowed(int result, const UsbSystemTransportPolicy& policy,
                                         bool explicitlyEnabled, bool repair)
{
    return explicitlyEnabled && !repair && !result && policy.version == 1 && policy.allowUas &&
           policy.observed == UsbSystemTransport::Uas;
}

// ---- BRKVOL target admission (12 Dec) ----
// One partition on the attested USB system disk may be opened for writes
// as an encrypted volume. It is named either by the loader's BVK1 record or
// by an owner receipt (bridge format command). The live GPT, with both copies
// already validated by the caller, must agree on every field. Brook never
// writes a GPT: the type stays what the owner made it.
inline constexpr uint8_t UsbBasicDataType[16] = {
    0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
inline constexpr uint8_t UsbLinuxDataType[16] = {
    0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4};

struct UsbEncryptedTarget {
    uint32_t partitionNumber = 0;   // 1-based GPT entry; entries 1 and 2 are never eligible
    uint64_t firstLba = 0, sectors = 0;
    uint8_t diskGuid[16]{};         // all-zero = not supplied (owner receipt path)
    uint8_t partitionGuid[16]{};    // unique partition GUID, always required
    bool requireBasicData = false;  // owner receipt: the type must be Microsoft Basic Data
};

enum class UsbEncryptedTargetCheck : uint8_t {
    Ok, BadRequest, NoEntry, Disk, Guid, Extent, Type, Overlap, Bounds
};

inline const char* UsbEncryptedTargetCheckName(UsbEncryptedTargetCheck c)
{
    switch (c) {
    case UsbEncryptedTargetCheck::Ok: return "ok";
    case UsbEncryptedTargetCheck::BadRequest: return "bad-request";
    case UsbEncryptedTargetCheck::NoEntry: return "no-entry";
    case UsbEncryptedTargetCheck::Disk: return "disk-guid-mismatch";
    case UsbEncryptedTargetCheck::Guid: return "partition-guid-mismatch";
    case UsbEncryptedTargetCheck::Extent: return "extent-mismatch";
    case UsbEncryptedTargetCheck::Type: return "type-mismatch";
    case UsbEncryptedTargetCheck::Overlap: return "overlaps-system-or-boot";
    case UsbEncryptedTargetCheck::Bounds: return "outside-disk";
    }
    return "unknown";
}

// `protect` lists byte windows that must stay outside the target (the system
// and boot extents). diskSectors is the parent's 512-byte sector count.
inline UsbEncryptedTargetCheck UsbEncryptedCheckTarget(const StrictGptHeader& gpt, const uint8_t* entries,
    uint64_t diskSectors, const UsbEncryptedTarget& t, const DeviceWriteWindow* protect, uint32_t protectCount)
{
    constexpr uint8_t zero[16] = {};
    if (!entries || t.partitionNumber < 3 || t.partitionNumber > gpt.count || !t.firstLba || !t.sectors ||
        t.sectors > ~uint64_t{0} / 512 - t.firstLba || UsbSystemBytesMatch(t.partitionGuid, zero, 16))
        return UsbEncryptedTargetCheck::BadRequest;
    if (!UsbSystemBytesMatch(t.diskGuid, zero, 16) && !UsbSystemBytesMatch(t.diskGuid, gpt.diskGuid, 16))
        return UsbEncryptedTargetCheck::Disk;
    const uint8_t* e = entries + uint64_t(t.partitionNumber - 1) * gpt.entrySize;
    if (StrictAllZero(e, 16)) return UsbEncryptedTargetCheck::NoEntry;
    if (!UsbSystemBytesMatch(e + 16, t.partitionGuid, 16)) return UsbEncryptedTargetCheck::Guid;
    const uint64_t first = StrictLe64(e + 32), last = StrictLe64(e + 40);
    if (last < first || first != t.firstLba || last - first + 1 != t.sectors) return UsbEncryptedTargetCheck::Extent;
    const bool basic = UsbSystemBytesMatch(e, UsbBasicDataType, 16);
    if (!(basic || (!t.requireBasicData && UsbSystemBytesMatch(e, UsbLinuxDataType, 16))))
        return UsbEncryptedTargetCheck::Type;
    if (first >= diskSectors || t.sectors > diskSectors - first) return UsbEncryptedTargetCheck::Bounds;
    const uint64_t start = first * 512, bytes = t.sectors * 512;
    for (uint32_t i = 0; i < protectCount; ++i) {
        const auto& w = protect[i];
        if (w.length && start < w.start + w.length && w.start < start + bytes) return UsbEncryptedTargetCheck::Overlap;
    }
    return UsbEncryptedTargetCheck::Ok;
}

inline void DiscardUnmanagedStickVolumeKey(BootVolumeKeyInbox& inbox, bool bootStick, bool configured)
{
    if (bootStick && !configured) inbox.Discard();
}

// Bound the key lifetime to the normal USB boot attempt. A later repair
// worker cannot inherit even a previously matched candidate.
struct UsbEncryptedBootKeyGuard {
    BootVolumeKeyInbox& inbox;
    ~UsbEncryptedBootKeyGuard() { inbox.Discard(); }
};

// Caller has validated both GPT copies, including cross-entry overlap, and
// matched entries 1 and 2 to the qualified ESP and BROOK_SYSTEM.
inline BootVolumeKeyIdentity UsbEncryptedPartition(const StrictGptHeader& gpt, const uint8_t* entries,
                                                    const BootVolumeKeyInbox& inbox)
{
    if (!inbox.Pending()) return {};
    constexpr uint8_t efiSystem[] = {
        0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
    };
    for (uint32_t i = 2; i < gpt.count; ++i) {
        const auto* entry = entries + uint64_t(i) * gpt.entrySize;
        if (StrictAllZero(entry, 16) || UsbSystemBytesMatch(entry, efiSystem, 16)) continue;
        BootVolumeKeyIdentity id{};
        id.partitionNumber = i + 1;
        id.firstLba = StrictLe64(entry + 32);
        id.sectors = StrictLe64(entry + 40) - id.firstLba + 1;
        __builtin_memcpy(id.diskGuid, gpt.diskGuid, sizeof id.diskGuid);
        __builtin_memcpy(id.partitionGuid, entry + 16, sizeof id.partitionGuid);
        if (inbox.MatchesPartition(id)) return id;
    }
    return {};
}

// Kernel write paths for an admitted target; host tests substitute fakes.
// Every write and UNMAP names the view as the lease owner, so the block layer
// refuses anything outside the leased P4 extent even if this class were wrong.
struct UsbEncryptedWriteOps {
    int (*write)(Device* parent, Device* owner, uint64_t offset, const void* data, uint64_t bytes);
    int (*unmap)(Device* parent, Device* owner, UsbUnmapBatch& batch);
    int (*flush)(Device* parent);
};

// Private view of one partition. Read-only until EnableWrites() after the
// caller has opened the driver window and installed the lease for exactly
// this extent. Never forwards DMA, window or transport controls.
class UsbEncryptedBacking {
public:
    UsbEncryptedBacking() = default;
    UsbEncryptedBacking(const UsbEncryptedBacking&) = delete;
    UsbEncryptedBacking& operator=(const UsbEncryptedBacking&) = delete;

    Device* Bind(Device* qualifiedParent, const BootVolumeKeyIdentity& identity, bool systemReady)
    {
        if (!systemReady || parent_ || !qualifiedParent || !qualifiedParent->ops ||
            !qualifiedParent->ops->read || !qualifiedParent->ops->ioctl ||
            identity.partitionNumber < 3 || DeviceBlockSize(qualifiedParent) != 512 ||
            qualifiedParent->ops->ioctl(qualifiedParent, DEVICE_IOCTL_READ_ONLY, nullptr) != 1 ||
            qualifiedParent->ops->ioctl(qualifiedParent, DEVICE_IOCTL_WRITE_FENCED, nullptr) != 0)
            return nullptr;
        const uint64_t blocks = DeviceBlockCount(qualifiedParent);
        if (!identity.firstLba || !identity.sectors || blocks > ~uint64_t{0} / 512 ||
            identity.firstLba >= blocks || identity.sectors > blocks - identity.firstLba) return nullptr;
        parent_ = qualifiedParent;
        parentBlocks_ = blocks;
        start_ = identity.firstLba * 512;
        length_ = identity.sectors * 512;
        view_ = {reinterpret_cast<const DeviceOps*>(&ops_), "usb-brkvol", DeviceType::Block, this};
        return &view_;
    }

    // The absolute byte extent the caller must window and lease.
    DeviceWriteWindow Extent() const { return {start_, length_}; }
    Device* View() { return parent_ ? &view_ : nullptr; }
    bool Writable() const { return writes_.write != nullptr; }

    bool EnableWrites(const UsbEncryptedWriteOps& ops)
    {
        if (!parent_ || writes_.write || !ops.write || !ops.flush) return false;
        writes_ = ops;
        return true;
    }

private:
    static int Read(Device* view, uint64_t offset, void* data, uint64_t bytes)
    {
        const auto& self = *static_cast<const UsbEncryptedBacking*>(view->priv);
        if (offset > self.length_ || bytes > self.length_ - offset || bytes > 0x7fffffffu || (bytes && !data))
            return -22;
        if (!bytes) return 0;
        auto* parent = self.parent_;
        if (DeviceBlockSize(parent) != 512 || DeviceBlockCount(parent) != self.parentBlocks_ ||
            parent->ops->ioctl(parent, DEVICE_IOCTL_WRITE_FENCED, nullptr) != 0) return -5;
        return parent->ops->read(parent, self.start_ + offset, data, bytes);
    }

    bool Fenced() const
    {
        return DeviceBlockSize(parent_) != 512 || DeviceBlockCount(parent_) != parentBlocks_ ||
               parent_->ops->ioctl(parent_, DEVICE_IOCTL_WRITE_FENCED, nullptr) != 0;
    }

    static int Write(Device* view, uint64_t offset, const void* data, uint64_t bytes)
    {
        auto& self = *static_cast<UsbEncryptedBacking*>(view->priv);
        if (!self.writes_.write) return -30;
        if (offset > self.length_ || bytes > self.length_ - offset || bytes > 0x7fffffffu || (bytes && !data))
            return -22;
        if (!bytes) return 0;
        if (self.Fenced()) return -5;
        return self.writes_.write(self.parent_, view, self.start_ + offset, data, bytes);
    }

    static int Unmap(UsbEncryptedBacking& self, Device* view, const UsbUnmapBatch& relative)
    {
        if (!self.writes_.unmap) return -95;
        if (!relative.ranges || !relative.count || relative.count > UsbUnmapMaxRanges) return -22;
        DeviceWriteWindow absolute[UsbUnmapMaxRanges];
        for (uint32_t i = 0; i < relative.count; ++i) {
            const auto& r = relative.ranges[i];
            if (!r.length || r.start % 512 || r.length % 512 || r.start > self.length_ ||
                r.length > self.length_ - r.start) return -22;
            absolute[i] = {self.start_ + r.start, r.length};
        }
        if (self.Fenced()) return -5;
        UsbUnmapBatch batch{absolute, relative.count};
        return self.writes_.unmap(self.parent_, view, batch);
    }

    static int Control(Device* view, uint32_t op, void* argument)
    {
        auto& self = *static_cast<UsbEncryptedBacking*>(view->priv);
        if (op == DEVICE_IOCTL_READ_ONLY) return self.writes_.write ? 0 : 1;
        if (op == DEVICE_IOCTL_WRITE_FENCED) return self.Fenced() ? 1 : 0;
        if (op == DEVICE_IOCTL_FLUSH) {
            if (!self.writes_.write) return 0;
            return self.Fenced() ? -5 : self.writes_.flush(self.parent_);
        }
        if (op == DEVICE_IOCTL_USB_UNMAP_LIMITS) {
            if (!self.writes_.unmap || !argument) return -95;
            return self.Fenced() ? -5 : self.parent_->ops->ioctl(self.parent_, op, argument);
        }
        if (op == DEVICE_IOCTL_USB_UNMAP)
            return argument ? Unmap(self, view, *static_cast<const UsbUnmapBatch*>(argument)) : -22;
        return -95;
    }

    static uint64_t Blocks(Device* view)
    {
        return static_cast<const UsbEncryptedBacking*>(view->priv)->length_ / 512;
    }

    static uint32_t BlockSize(Device*) { return 512; }

    inline static const BlockDeviceOps ops_{Read, Write, Control, nullptr, Blocks, BlockSize};
    UsbEncryptedWriteOps writes_{};
    Device* parent_ = nullptr;
    uint64_t parentBlocks_ = 0, start_ = 0, length_ = 0;
    Device view_{};
};

} // namespace brook
