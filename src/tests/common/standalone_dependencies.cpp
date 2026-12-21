// Standalone test ELFs do not load modules or initialize physical devices.
// Their callbacks have static lifetime; hardware observations fail closed.
#include "acpi.h"
#include "cpu.h"
#include "module.h"
#include "gpt.h"
#include "device_storage_policy.h"

extern "C" uint8_t __text_start[], __kernel_end[];

namespace brook {
bool ModuleRetainAddresses(const uintptr_t* addresses, uint32_t count)
{
    if (!addresses || !count) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (addresses[i] < reinterpret_cast<uintptr_t>(__text_start) ||
            addresses[i] >= reinterpret_cast<uintptr_t>(__kernel_end)) return false;
    return true;
}

// No partition scanner in standalone ELFs: no device is ever a partition.
__attribute__((weak)) bool PartitionWriteWithAdmission(Device*, uint64_t, const void*, uint64_t, DeviceWriteResult&) { return false; }
__attribute__((weak)) Device* PartitionParentDevice(Device*) { return nullptr; }
__attribute__((weak)) Device* PartitionPoolParent(const Device*) { return nullptr; }
// No AHCI controller in standalone ELFs: generic storage writes fail closed.
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
__attribute__((weak)) int AhciGenericDataWrite(const GenericAhciWriteScope&, uint64_t, const void*, uint64_t) { return -1; }
__attribute__((weak)) int AhciGenericDataFlush(const GenericAhciWriteScope&) { return -1; }
#endif
__attribute__((weak)) bool PartitionExtent(Device*, uint64_t*, uint64_t*) { return false; }

bool AcpiClassifyBootRange(uint64_t, uint32_t, BootResourceClassification& result)
{
    result = {};
    return false;
}

// No kvmclock or TSC clock source in standalone ELFs: the page-table owner
// timing in virtual_memory.cpp (pte_owner_timing.inc) reads no clock and its
// diagnostic windows record zero.
__attribute__((weak)) bool KvmClockAvailable() { return false; }
__attribute__((weak)) bool KvmClockReadStableNs(uint64_t*) { return false; }
__attribute__((weak)) bool TscClockAvailable() { return false; }
__attribute__((weak)) uint64_t TscClockReadNs() { return 0; }
}

extern "C" bool CpuWriteCombiningReady() { return false; }
bool CpuPrepareFramebufferWc(uint64_t, uint64_t) { return false; }

namespace brook { extern "C" __attribute__((weak)) void KPrintf(const char*, ...) {} }
