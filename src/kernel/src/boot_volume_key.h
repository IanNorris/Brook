#pragma once

#include "../../shared/boot_protocol/boot_protocol.h"

namespace brook {

struct BootVolumeKeyIdentity {
    uint32_t partitionNumber;
    uint64_t firstLba, sectors;
    uint8_t diskGuid[16], partitionGuid[16], volumeUuid[16];
};

inline bool BootVolumeNonzero(const uint8_t* p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        if (p[i]) return true;
    return false;
}

inline bool BootVolumeEqual(const uint8_t* a, const uint8_t* b, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

inline void BootVolumeWipe(void* p, uint32_t n)
{
    auto* bytes = static_cast<volatile uint8_t*>(p);
    for (uint32_t i = 0; i < n; ++i) bytes[i] = 0;
}

// Trust an exact reserved descriptor only when no other descriptor or known
// live boot allocation overlaps it. This proves ownership, independent of the
// reference, so a marked page can also be scrubbed after a refused handoff.
inline uint64_t BootVolumeReservedPage(const BootProtocol* boot)
{
    if (!boot || boot->magic != BootProtocolMagic || boot->version < 5 ||
        !boot->memoryMap || !boot->memoryMapCount || boot->memoryMapCount > 4096) return 0;
    const MemoryDescriptor* owner = nullptr;
    for (uint32_t i = 0; i < boot->memoryMapCount; ++i) {
        const auto& d = boot->memoryMap[i];
        if (!(d._reserved & BootMemoryVolumeKey)) continue;
        if (owner || d.type != MemoryType::Reserved || d._reserved != BootMemoryVolumeKey || d.pageCount != 1)
            return 0;
        owner = &d;
    }
    if (!owner) return 0;
    const uint64_t start = owner->physicalStart;
    const uint64_t bytes = BootVolumeKeyPageBytes;
    if (start < BootVolumeKeyMinimum || start > BootVolumeKeyLimit - bytes || start % bytes) return 0;
    const auto disjoint = [&](uint64_t base, uint64_t length) {
        return !length || (length <= ~uint64_t{0} - base && (base >= start + bytes || base + length <= start));
    };
    for (uint32_t i = 0; i < boot->memoryMapCount; ++i) {
        const auto& d = boot->memoryMap[i];
        if (&d != owner && (d.pageCount > ~uint64_t{0} / bytes || !disjoint(d.physicalStart, d.pageCount * bytes)))
            return 0;
    }
    const auto& fb = boot->framebuffer;
    if (boot->kernelPhysPages > ~uint64_t{0} / bytes ||
        !disjoint(boot->kernelPhysBase, boot->kernelPhysPages * bytes) ||
        !disjoint(boot->initrdPhysBase, boot->initrdSize) ||
        !disjoint(fb.physicalBase, uint64_t(fb.stride) * fb.height)) return 0;
    return start;
}

enum class BootVolumeKeyCapture { Absent, Refused, Discarded, Pending };

class BootVolumeKeyInbox {
    bool inspected_ = false, managed_ = false, pending_ = false;
    BootVolumeKeyRecord record_{};

public:
    BootVolumeKeyInbox() = default;
    BootVolumeKeyInbox(const BootVolumeKeyInbox&) = delete;
    BootVolumeKeyInbox& operator=(const BootVolumeKeyInbox&) = delete;

    // Map returns the verified writable supervisor mapping of the full page.
    // It is never called for an unowned or ambiguous physical address.
    template<class Map>
    BootVolumeKeyCapture Capture(const BootProtocol* boot, bool retain, Map map)
    {
        if (inspected_) return BootVolumeKeyCapture::Refused;
        inspected_ = true;
        const bool advertised = boot && boot->magic == BootProtocolMagic && BootHasVolumeKey(boot);
        const uint64_t physical = BootVolumeReservedPage(boot);
        managed_ = advertised || physical;
        if (!physical) return advertised ? BootVolumeKeyCapture::Refused : BootVolumeKeyCapture::Absent;
        auto* page = map(physical);
        if (!page) return BootVolumeKeyCapture::Refused;
        if (advertised && retain) {
            const auto& ref = boot->volumeKey;
            if (ref.physical == physical && ref.pageBytes == BootVolumeKeyPageBytes && !ref.reserved) {
                const auto& r = *reinterpret_cast<const BootVolumeKeyRecord*>(page);
                constexpr uint64_t maxSectors = ~uint64_t{0} / 512;
                if (r.magic == BootVolumeKeyMagic && r.version == BootVolumeKeyVersion && r.bytes == sizeof r &&
                    !r.reserved && r.partitionNumber && r.partitionNumber <= 128 &&
                    r.firstLba && r.firstLba < maxSectors && r.sectors && r.sectors <= maxSectors - r.firstLba &&
                    BootVolumeNonzero(r.diskGuid, sizeof r.diskGuid) &&
                    BootVolumeNonzero(r.partitionGuid, sizeof r.partitionGuid) &&
                    BootVolumeNonzero(r.volumeUuid, sizeof r.volumeUuid) &&
                    BootVolumeNonzero(r.vmk, sizeof r.vmk) &&
                    !BootVolumeNonzero(page + sizeof r, BootVolumeKeyPageBytes - sizeof r)) {
                    record_ = r;
                    pending_ = true;
                }
            }
        }
        BootVolumeWipe(page, BootVolumeKeyPageBytes);
        if (pending_) return BootVolumeKeyCapture::Pending;
        return advertised && retain ? BootVolumeKeyCapture::Refused : BootVolumeKeyCapture::Discarded;
    }

    bool Managed() const { return managed_; }
    bool Pending() const { return pending_; }
    bool MatchesPartition(const BootVolumeKeyIdentity& id) const
    {
        return pending_ && id.partitionNumber == record_.partitionNumber &&
               id.firstLba == record_.firstLba && id.sectors == record_.sectors &&
               BootVolumeEqual(id.diskGuid, record_.diskGuid, sizeof id.diskGuid) &&
               BootVolumeEqual(id.partitionGuid, record_.partitionGuid, sizeof id.partitionGuid);
    }

    // Identity only (never the key), for the caller's live-GPT admission.
    bool PendingIdentity(BootVolumeKeyIdentity& out) const
    {
        if (!pending_) return false;
        out = {};
        out.partitionNumber = record_.partitionNumber;
        out.firstLba = record_.firstLba;
        out.sectors = record_.sectors;
        for (uint32_t i = 0; i < 16; ++i) {
            out.diskGuid[i] = record_.diskGuid[i];
            out.partitionGuid[i] = record_.partitionGuid[i];
            out.volumeUuid[i] = record_.volumeUuid[i];
        }
        return true;
    }

    bool Matches(const BootVolumeKeyIdentity& id) const
    {
        return MatchesPartition(id) && BootVolumeEqual(id.volumeUuid, record_.volumeUuid, sizeof id.volumeUuid);
    }

    bool Take(const BootVolumeKeyIdentity& id, uint8_t (&vmk)[32])
    {
        if (!Matches(id)) return false;
        for (uint32_t i = 0; i < sizeof vmk; ++i) vmk[i] = record_.vmk[i];
        Discard();
        return true;
    }

    void Discard()
    {
        BootVolumeWipe(&record_, sizeof record_);
        pending_ = false;
    }
};

BootVolumeKeyInbox& KernelBootVolumeKey();
void CaptureBootVolumeKey(const BootProtocol* boot);
// Option C (13 Dec): the loader's pre-cap PCRs and PCR 4 events, copied at
// boot when the loader handed off a volume key with them; null otherwise.
const BootTpmContext* KernelBootTpmContext();

} // namespace brook
