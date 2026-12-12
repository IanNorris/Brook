#pragma once
#include <Uefi.h>
#include "boot_protocol/boot_protocol.h"

namespace brook
{
namespace bootloader
{

// Search the UEFI configuration table for the ACPI 2.0 RSDP.
// Returns false if not found (ACPI 2.0 is required).
bool AcpiInit(EFI_SYSTEM_TABLE* systemTable, brook::AcpiInfo& outAcpi);

// Find the SMBIOS entry point (3.0 preferred, else 2.x) in the configuration
// table. Optional: returns false and leaves outSmbios zero when absent.
bool SmbiosInit(EFI_SYSTEM_TABLE* systemTable, brook::BootSmbios& outSmbios);

} // namespace bootloader
} // namespace brook
