#include "boot_volume_key.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"

namespace brook {
namespace {
BootVolumeKeyInbox g_volumeKey;
}

BootVolumeKeyInbox& KernelBootVolumeKey() { return g_volumeKey; }

void CaptureBootVolumeKey(const BootProtocol* boot)
{
#if defined(BROOK_VOLUME_ENCRYPTION) && !defined(BROOK_SSD_GUARD_CHECK)
    constexpr bool retain = true;
#else
    constexpr bool retain = false;
#endif
    const auto status = g_volumeKey.Capture(boot, retain, [&](uint64_t physical) -> uint8_t* {
        constexpr uint64_t pageBytes = BootVolumeKeyPageBytes;
        const auto aliases = [&](const void* object, uint64_t size) {
            const auto start = reinterpret_cast<uint64_t>(object);
            if (!start || !size || size - 1 > ~uint64_t{0} - start) return true;
            const uint64_t first = start & ~(pageBytes - 1);
            const uint64_t last = (start + size - 1) & ~(pageBytes - 1);
            for (uint64_t p = first;; p += pageBytes) {
                if (VmmVirtToPhys(KernelPageTable, VirtualAddress(p)).raw() == physical) return true;
                if (p == last) return false;
            }
        };
        // Translation, not a dereference. Cover the maximum handoff extent
        // even when the optional record is absent or the loader is older.
        if (aliases(boot, sizeof *boot) || aliases(boot->memoryMap,
            uint64_t(boot->memoryMapCount) * sizeof(MemoryDescriptor))) return nullptr;
        const auto address = PhysToVirt(PhysicalAddress(physical));
        const auto end = address + (BootVolumeKeyPageBytes - 1);
        if (VmmVirtToPhys(KernelPageTable, address).raw() != physical ||
            VmmVirtToPhys(KernelPageTable, end).raw() != physical + BootVolumeKeyPageBytes - 1) return nullptr;
        return reinterpret_cast<uint8_t*>(address.raw());
    });
    if (status == BootVolumeKeyCapture::Refused) KPrintf("cryptvol: boot key handoff refused\n");
}
} // namespace brook
