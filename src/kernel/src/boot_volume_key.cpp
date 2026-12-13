#include "boot_volume_key.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"

namespace brook {
namespace {
BootVolumeKeyInbox g_volumeKey;
BootTpmContext g_tpmContext;
bool g_tpmContextValid;
}

BootVolumeKeyInbox& KernelBootVolumeKey() { return g_volumeKey; }
const BootTpmContext* KernelBootTpmContext() { return g_tpmContextValid ? &g_tpmContext : nullptr; }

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
    // Read only beside an accepted key: the flag is set by loaders that know
    // the field, so an older loader's shorter handoff is never read past.
    if (g_volumeKey.Pending() && BootHasTpmContext(boot)) {
        g_tpmContext = boot->tpmContext;
        g_tpmContextValid = (g_tpmContext.flags & BootTpmPcrsValid) != 0;
        // Public measurement values only (no secrets): PCR 4 and the boot
        // application digest let a host check the pre-seal prediction.
        char pcr4[65], application[65] = "-";
        const auto hex = [](char* out, const uint8_t* bytes) {
            static constexpr char digits[] = "0123456789abcdef";
            for (unsigned i = 0; i < 32; ++i) {
                out[2 * i] = digits[bytes[i] >> 4];
                out[2 * i + 1] = digits[bytes[i] & 15];
            }
            out[64] = 0;
        };
        hex(pcr4, g_tpmContext.pcr4);
        for (unsigned e = 0; e < g_tpmContext.eventCount; ++e)
            if (g_tpmContext.events[e].type == 0x80000003u) hex(application, g_tpmContext.events[e].sha256);
        KPrintf("cryptvol: tpm context flags=0x%x events=%u log=%u unlock-slot=%d pcr4=%s app=%s\n",
                g_tpmContext.flags, g_tpmContext.eventCount, g_tpmContext.logStatus, g_tpmContext.unlockSlot, pcr4,
                application);
    }
}
} // namespace brook
