#pragma once

#include <stdint.h>
#include "acpi_tables.h"
#include "boot_resource_map.h"

// ACPI subsystem — parses RSDP → XSDT/RSDT → MADT without external libraries.
//
// Only the tables needed for LAPIC/IOAPIC bringup are parsed at this stage.
// Future: use ACPICA for full AML support (device enumeration, power management).
//
// All pointers are physical addresses mapped through the identity map.
// Must be called after VmmInit() but before ApicInit().

namespace brook {

// Maximum processors we track from the MADT.
static constexpr uint32_t ACPI_MAX_PROCESSORS = 64;

// Information extracted from the MADT (Multiple APIC Description Table).
struct MadtInfo
{
    uint64_t localApicPhysical;   // Physical address of LAPIC MMIO registers
    uint64_t ioApicPhysical;      // Physical address of first I/O APIC (0 if none)
    uint32_t ioApicGsiBase;       // GSI base for the I/O APIC

    uint32_t processorCount;                          // Number of enabled processors
    uint8_t  apicIds[ACPI_MAX_PROCESSORS];            // Local APIC IDs (in order)
    uint8_t  processorIds[ACPI_MAX_PROCESSORS];       // ACPI Processor IDs
};

// Initialise the ACPI subsystem from the RSDP physical address.
// Locates and parses the MADT; stores results in an internal structure.
// Returns true on success, false if RSDP is null or tables are corrupt.
struct MemoryDescriptor;
bool AcpiInit(uint64_t rsdpPhysical,const MemoryDescriptor* memoryMap,uint32_t memoryMapCount);
// Frozen descriptor only; discovery never writes hardware registers.
const AcpiResetInfo& AcpiGetResetInfo();
AcpiS5Info AcpiGetS5Info();
const AcpiPmTimerInfo& AcpiGetPmTimerInfo();
// Validated legacy ACPI descriptors. Discovery performs no register I/O.
const AcpiLegacyPowerInfo& AcpiGetLegacyPowerInfo();
const AcpiSciRoute& AcpiGetSciRoute();
#ifdef BROOK_DELL_ACPI_MONITOR
// Returns the real RSDP only when the pinned Dell FADT, MADT, and all
// executable ACPI tables match. Table mapping does not authorize AML I/O.
// Diagnostics for a refused admission: the first failed check, the combined
// hash actually seen and the lengths/SHA-256 prefixes of FADT and MADT (the
// AML tables can be compared with the read-only inventory instead).
struct AcpiDellAdmitDiag {const char* reason;uint8_t hash[32];uint32_t fadtLength,madtLength,ssdts,fadts,madts;uint8_t fadtHash[8],madtHash[8];uint8_t madt[256];};
uint64_t AcpiAdmitDellMonitorFirmware(AcpiDellAdmitDiag* diag=nullptr);
bool AcpiFirmwareRange(uint64_t address,uint32_t bytes);
#endif

// Return parsed MADT information.  Valid only after AcpiInit() returns true.
const MadtInfo& AcpiGetMadt();

// Find a table by its 4-character signature (e.g. "HPET", "FACP").
// Returns the physical address of the table header, or 0 if not found/invalid. Tables have bounded lengths and checked checksums.
uint64_t AcpiFindTable(const char* signature);
// Firmware Basic Boot Performance record via FPDT -> FBPT. The FBPT must lie
// in firmware-reserved/ACPI memory from the boot map. False if absent/invalid.
struct FpdtBootRecord;
bool AcpiReadBootPerformance(FpdtBootRecord& out);
// Boot Error Record Table: the firmware's record of an error that ended the
// previous boot (e.g. a fatal machine check it caught). Read-only.
struct AcpiBootErrorRecord {
    bool present=false,regionRead=false;
    uint32_t regionLength=0;uint64_t region=0;
    uint32_t blockStatus=0,dataLength=0,severity=0;
};
bool AcpiReadBootErrorRecord(AcpiBootErrorRecord& out);
// Kernel-internal NVS validation/read helpers. These are not debug commands;
// consumers must select audited fields and never accept caller addresses.
bool AcpiNvsContains(uint64_t address,uint32_t bytes);
bool AcpiNvsRead(uint64_t address,void* out,uint32_t bytes);
// Classification only: this never maps or reads the indicated device range.
bool AcpiMmioMapValid();
bool AcpiMmioContains(uint64_t address,uint32_t bytes);
// Telemetry only: all original descriptor types and uncovered spans, not an
// ownership check. Consumers must never expose caller-selected addresses.
bool AcpiClassifyBootRange(uint64_t address,uint32_t bytes,BootResourceClassification& result);
// Read-only firmware inventory: index 0 is DSDT; subsequent indices select
// validated SSDT, DMAR, WDAT, TPM2 or TCPA entries. No caller-supplied physical addresses.
uint32_t AcpiInventoryCount();
bool AcpiInventoryRead(uint32_t index,uint32_t offset,void* out,uint32_t bytes,AcpiSdtHeader& header);
// Copy exactly one checksum-validated DMAR into caller-owned memory. Rejects
// duplicate or unreadable root entries and never follows addresses in DMAR.
// Header of inventory entry index (0 = DSDT); any signature, header only.
bool AcpiInventoryHeader(uint32_t index,AcpiSdtHeader& header);
// Copy one unique checksum-validated MCFG or DMAR; other signatures refused.
bool AcpiUniqueTableCopy(const char* signature,void* out,uint32_t capacity,uint32_t& bytes);
// Copy only the fixed prefix of a unique TPM table. Event-log addresses are not exposed.
enum class AcpiTpmTableResult : uint8_t { Absent, Found, Invalid };
AcpiTpmTableResult AcpiTpmTablePrefix(bool tpm2,uint8_t* prefix);
bool AcpiUniqueDmarCopy(void* out,uint32_t capacity,uint32_t& bytes);

} // namespace brook
