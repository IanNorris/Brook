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

// Private read-only view. Never registers the raw extent or forwards writes,
// flushes, device ioctls, or DMA requests to the parent.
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
        view_ = {reinterpret_cast<const DeviceOps*>(&ops_), "usb-brkvol-ro", DeviceType::Block, this};
        return &view_;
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

    static int DenyWrite(Device*, uint64_t, const void*, uint64_t) { return -30; }

    static int Control(Device*, uint32_t op, void*)
    {
        if (op == DEVICE_IOCTL_READ_ONLY) return 1;
        if (op == DEVICE_IOCTL_FLUSH) return 0;
        return -95;
    }

    static uint64_t Blocks(Device* view)
    {
        return static_cast<const UsbEncryptedBacking*>(view->priv)->length_ / 512;
    }

    static uint32_t BlockSize(Device*) { return 512; }

    inline static const BlockDeviceOps ops_{Read, DenyWrite, Control, nullptr, Blocks, BlockSize};
    Device* parent_ = nullptr;
    uint64_t parentBlocks_ = 0, start_ = 0, length_ = 0;
    Device view_{};
};

} // namespace brook
