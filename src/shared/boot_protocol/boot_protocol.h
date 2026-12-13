#pragma once
#include "boot_feature_files.h"
#include "boot_install_volumes.h"
#include "boot_install_policy.h"
#include "boot_install_access.h"
#include "boot_install_storage.h"

#include <stdint.h>

namespace brook
{

constexpr uint32_t BootProtocolMagic   = 0xB007B007u;
// Stays 5: existing kernels (installed slots and recovery pairs) reject or
// degrade on any other value (EFI runtime inventory and EFI power-off accept
// only 3..5 / exactly 5). Later additions are appended and announced through
// BootProtocol::extensions instead of a version bump.
constexpr uint32_t BootProtocolVersion = 5u;

// BootProtocol::extensions value when the appended `timing` block is valid.
// Older loaders zero-initialise the struct, so they leave this 0.
constexpr uint32_t BootExtensionTimingMagic = 0x54494D45u; // 'TIME'

// Our own memory type enum - does NOT use UEFI types (kernel has no UEFI dependency)
enum class MemoryType : uint32_t
{
    Free,             // Available for general use
    Reserved,         // Firmware reserved, do not touch
    AcpiReclaimable,  // ACPI tables - can be freed after use
    AcpiNvs,          // ACPI non-volatile storage - must preserve
    Mmio,             // Memory-mapped I/O region
    Unusable,         // Defective/unusable memory
    Kernel,           // Kernel image
    KernelStack,      // Initial kernel stack
    BootData,         // Boot protocol struct + memory map (free after consuming)
    Framebuffer,      // Linear framebuffer
    BootloaderCode,   // Bootloader code (can be freed after jumping to kernel)
    Initrd,           // Initial ramdisk loaded by bootloader (freeable after use)
};

struct MemoryDescriptor
{
    uint64_t   physicalStart;  // Physical base address, 4KB aligned
    uint64_t   pageCount;      // Size in 4KB pages
    MemoryType type;
    // Optional extension: zero from older loaders. Runtime descriptors carry
    // UEFI's low attribute bits and the markers below; no service is enabled
    // merely because these flags are present.
    uint32_t   _reserved;
};

constexpr uint32_t BootMemoryEfiRuntime = 1u << 31;
constexpr uint32_t BootMemoryEfiRuntimeCode = 1u << 30;
constexpr uint32_t BootMemoryEfiRuntimeData = 1u << 29;
constexpr uint32_t BootMemoryEfiAttributesMask = (1u << 28) - 1;
// An exact non-runtime Reserved descriptor for one loader-owned secret page.
constexpr uint32_t BootMemoryVolumeKey = 1u << 28;

// Runtime memory must never enter the page allocator even if a firmware map
// reports an unexpectedly reclaimable type. MMIO keeps its classification.
constexpr MemoryDescriptor BootMemoryDescriptor(uint64_t start, uint64_t pages,
    MemoryType type, uint64_t efiAttributes, bool runtimeCode, bool runtimeData)
{
    constexpr uint64_t efiRuntime = 1ull << 63;
    if (!(efiAttributes & efiRuntime)) return {start, pages, type, 0};
    const uint32_t flags = BootMemoryEfiRuntime |
        (runtimeCode ? BootMemoryEfiRuntimeCode : 0) |
        (runtimeData ? BootMemoryEfiRuntimeData : 0) |
        (static_cast<uint32_t>(efiAttributes) & BootMemoryEfiAttributesMask);
    return {start, pages, type == MemoryType::Mmio ? type : MemoryType::Reserved, flags};
}

enum class PixelFormat : uint32_t
{
    Bgr8,     // Blue[7:0] Green[15:8] Red[23:16] X[31:24] - most common
    Rgb8,     // Red[7:0]  Green[15:8] Blue[23:16] X[31:24]
    Bitmask,  // Described by bitmask fields below
};

struct PixelBitmask
{
    uint32_t red;
    uint32_t green;
    uint32_t blue;
    uint32_t reserved;
};

struct Framebuffer
{
    uint64_t     physicalBase;  // Physical address of first pixel
    uint32_t     width;         // Pixels per row
    uint32_t     height;        // Number of rows
    uint32_t     stride;        // Bytes per row (stride >= width * 4)
    PixelFormat  format;
    PixelBitmask bitmask;       // Only valid if format == Bitmask
};

struct AcpiInfo
{
    uint64_t rsdpPhysical;      // Physical address of ACPI 2.0 RSDP
};

constexpr uint32_t BootTimingValid      = 1u << 0; // stamps below were taken
constexpr uint32_t BootTimingWaitRan    = 1u << 1; // the boot-menu wait ran
constexpr uint32_t BootTimingWaitKey    = 1u << 2; // a recovery key ended the wait
constexpr uint32_t BootTimingRecovery   = 1u << 3; // recovery pair selected (key or guard)
constexpr uint32_t BootTimingGuardSlot  = 1u << 4; // verified A/B selector metadata follows timing
constexpr uint32_t BootTimingGuardEmergency = 1u << 5; // journal required recovery, but no recovery pair verified
constexpr uint32_t BootTimingBootStick = 1u << 6; // bootStick (volume identity + file set) follows guardSlot
constexpr uint32_t BootTimingHeadless  = 1u << 7; // no GOP: framebuffer is a loader-reserved RAM surface nobody scans out

constexpr uint32_t BootTimingFeatureFiles = 1u << 8;
constexpr uint32_t BootTimingTrialKeep = 1u << 9;
constexpr uint32_t BootTimingCatalog = 1u << 10; // bootCatalog follows featureFiles
// Bits 11-16 carry the generic (Dell) signed-install records below. The
// frozen generic loader on installed Dells emits them, so they cannot move.
// Bit 12 is shared: it means BootTimingFeatureSafe only on boot-stick (RTX)
// handoffs (BootTimingBootStick set, see BootFeatureSafeRequested), and
// BootTimingInstallPolicy only on generic install handoffs, which never set
// BootTimingBootStick. The encrypted-volume key handoff that main reserved
// bit 11 for takes bit 17 instead (BootTimingVolumeKey, Ian 12 Dec).
constexpr uint32_t BootTimingFeatureSafe = 1u << 12; // F8 even on slots without journal files (boot stick only)
constexpr uint32_t BootTimingInstallVolumes = 1u << 11; // installVolumes follows bootCatalog
constexpr uint32_t BootTimingInstallPolicy = 1u << 12; // installPolicy follows installVolumes (generic only)
constexpr uint32_t BootTimingInstallAccess = 1u << 13; // installAccess follows installPolicy
constexpr uint32_t BootTimingInstallStorage = 1u << 14; // installStorage follows installAccess
constexpr uint32_t BootTimingInstallRecoveryLog = 1u << 15; // follows installStorage
constexpr uint32_t BootTimingVerifiedKernel = 1u << 16; // follows installRecoveryLog
// Bit 17: the encrypted-volume key handoff (volumeKey, after smbios).
constexpr uint32_t BootTimingVolumeKey = 1u << 17;
constexpr uint32_t BootTimingSmbios = 1u << 18; // smbios (after verifiedKernel) names the SMBIOS entry point
// tpmContext (after volumeKey): pre-cap PCRs and PCR 4 event digests for the
// kernel's reseal pre-seal (option C, 13 Dec). No secrets.
constexpr uint32_t BootTimingTpmContext = 1u << 19;

struct BootTiming
{
    uint64_t loaderEntryTsc;     // first instruction of EfiMain
    uint64_t waitStartTsc;       // boot-menu wait start (0 when it did not run)
    uint64_t waitEndTsc;         // boot-menu wait end   (0 when it did not run)
    uint64_t exitBootServicesTsc;// immediately before ExitBootServices
    uint64_t kernelJumpTsc;      // immediately before the jump to the kernel
    uint32_t flags;              // BootTiming* bits
    uint32_t waitConfiguredMs;   // configured wait (0 when the menu is disabled)
    uint32_t waitKeyCount;       // keystrokes ConIn returned during the wait
    uint32_t waitLastKey;        // last one: ScanCode | UnicodeChar << 16
};

struct BootGuardSlot
{
    uint64_t generation;
    uint32_t slot;
    uint32_t reserved;
    uint8_t selectorDigest[32]; // SHA-256 of the entire verified selector
};

// Boot volume and file set chosen by a STICK_SETS=1 loader (smoke stick).
struct BootStick
{
    uint32_t volumeValid;        // 1: the fields below came from a GPT HD device-path node
    uint32_t partitionNumber;    // GPT entry number (1-based)
    uint64_t firstLba, sectors;  // partition extent in 512-byte LBAs
    uint8_t  partitionGuid[16];  // GPT unique partition GUID (on-disk byte order)
    uint32_t set;                // BROOK_STICK_* location with optional managed update bit
    uint32_t trial;              // BROOK_STICK_TRIAL_* (stick_set.h)
    uint8_t  kernelSha256[32];   // digest of the kernel file the loader verified
    uint8_t  initrdSha256[32];
};

struct BootCatalogHandoff
{
    uint64_t id, trial;
    uint64_t kernelBytes, initrdBytes;
    uint32_t platform, reserved;
    uint8_t kernelSha256[32], initrdSha256[32];
};

constexpr uint32_t BootVerifiedKernelVersion = 1;
struct BootVerifiedKernel
{
    uint32_t version, size;
    uint8_t sha256[32]; // Exact raw ELF verified against an authenticated pair.
};
static_assert(sizeof(BootVerifiedKernel) == 40, "verified kernel handoff layout changed");

inline bool BootVerifiedKernelValid(const BootVerifiedKernel& kernel)
{
    if (kernel.version != BootVerifiedKernelVersion || kernel.size != sizeof(kernel)) return false;
    uint8_t nonzero = 0;
    for (const auto byte : kernel.sha256) nonzero |= byte;
    return nonzero != 0;
}

// Physical address of the SMBIOS entry point the loader found in the UEFI
// configuration table: major 3 for the 64-bit "_SM3_" entry, 2 for "_SM_".
// The kernel validates anchors and checksums itself (platform identity).
struct BootSmbios
{
    uint64_t entryPhysical;
    uint32_t major;
    uint32_t reserved;
};
static_assert(sizeof(BootSmbios) == 16, "SMBIOS handoff layout changed");

constexpr uint32_t BootVolumeKeyMagic = 0x314b5642u; // 'BVK1'
constexpr uint16_t BootVolumeKeyVersion = 1;
constexpr uint32_t BootVolumeKeyPageBytes = 4096;
constexpr uint64_t BootVolumeKeyMinimum = 1ull << 20;
constexpr uint64_t BootVolumeKeyLimit = 1ull << 32;

struct BootVolumeKeyRef
{
    uint64_t physical;
    uint32_t pageBytes;
    uint32_t reserved;
};

// At the start of the reserved page. GUIDs are in on-disk byte order.
// LBAs use 512-byte sectors. The rest of the page must be zero.
struct BootVolumeKeyRecord
{
    uint32_t magic;
    uint16_t version, bytes;
    uint32_t partitionNumber, reserved;
    uint64_t firstLba, sectors;
    uint8_t diskGuid[16], partitionGuid[16], volumeUuid[16], vmk[32];
};
static_assert(sizeof(BootVolumeKeyRef) == 16);
static_assert(sizeof(BootVolumeKeyRecord) == 112);
static_assert(__builtin_offsetof(BootVolumeKeyRecord, vmk) == 80);

// Option C (13 Dec): what the kernel needs to seal a TPM-only slot for a staged
// loader. PCR values are SHA-256, read after the authority extend of PCR 12
// and before the cap; events are this boot's PCR 4 events in log order.
constexpr uint32_t BootTpmContextVersion = 1;
constexpr unsigned BootTpmContextEvents = 16;
constexpr uint32_t BootTpmPcrsValid = 1u << 0;
constexpr uint32_t BootTpmEventsValid = 1u << 1;
constexpr uint32_t BootTpmUnlockedByTpm = 1u << 2;
constexpr uint32_t BootTpmResealed = 1u << 3;   // the loader wrote a TPM-only slot this boot

struct BootTpmEvent
{
    uint32_t type;
    uint32_t reserved;
    uint8_t sha256[32];
};

struct BootTpmContext
{
    uint32_t version, bytes;
    uint32_t flags;
    int32_t unlockSlot;            // BRKVOL slot that opened the volume, -1 when unknown
    uint8_t pcr4[32], pcr7[32], pcr12[32];
    uint32_t eventCount;
    uint32_t logStatus;            // pcr4::LogError of the loader's parse (0 ok)
    BootTpmEvent events[BootTpmContextEvents];
};
static_assert(sizeof(BootTpmEvent) == 40);
static_assert(sizeof(BootTpmContext) == 760);

struct BootProtocol
{
    uint32_t magic;              // Must equal BootProtocolMagic
    uint32_t version;            // Must equal BootProtocolVersion

    Framebuffer framebuffer;
    AcpiInfo    acpi;

    MemoryDescriptor* memoryMap;   // Array of MemoryDescriptor, in physical address order
    uint32_t          memoryMapCount;
    uint32_t          _reserved;

    uint64_t kernelPhysBase;    // Physical address of the loaded kernel image
    uint64_t kernelPhysPages;   // Size of kernel image in 4KB pages (includes BSS)

    uint64_t initrdPhysBase;    // Physical address of initrd image (0 if none)
    uint64_t initrdSize;        // Size of initrd image in bytes (0 if none)

    // Version 3: physical ResetSystem entrypoint, or zero if the loader could
    // not validate that it lies in firmware runtime code. A version-2 handoff
    // ends at initrdSize; consumers must check version before reading this.
    uint64_t efiResetSystemPhysical;
    // Version 4: fingerprint of firmware's actual runtime page PAT indices
    // before changing CR3, plus the PAT MSR and indices used in that walk.
    uint64_t efiRuntimeCacheFingerprint;
    uint64_t efiRuntimePat;
    uint32_t efiRuntimePatSlots;
    uint32_t efiRuntimeCacheValid;
    // Version 5: fingerprint of the boot CPU's firmware MTRR registers.
    uint64_t efiRuntimeMtrrFingerprint;
    uint32_t efiRuntimeMtrrValid;
    // Formerly efiRuntimeMtrrReserved (always 0). Equals
    // BootExtensionTimingMagic when `timing` below is present.
    uint32_t extensions;
    // Extension (extensions == BootExtensionTimingMagic): raw boot-CPU TSC
    // values taken by the loader. An older loader's handoff ends above;
    // consumers must check `extensions` before reading these.
    // A zero stamp was not taken. The kernel converts them with its own
    // calibrated TSC frequency; the loader performs no conversion.
    BootTiming timing;
    // The original timing extent stays intact for installed kernels.
    // Read this field only when the loader advertises BootTimingGuardSlot.
    BootGuardSlot guardSlot;
    // Read only when timing.flags has BootTimingBootStick.
    BootStick bootStick;
    // Present only when timing.flags has BootTimingFeatureFiles.
    BootFeatureFiles featureFiles;
    // Read only with BootTimingCatalog. Older fields keep their exact offsets.
    BootCatalogHandoff bootCatalog;
    // Read only when timing.flags advertises BootTimingInstallVolumes.
    BootInstallVolumes installVolumes;
    // Read only when timing.flags advertises BootTimingInstallPolicy.
    BootInstallPolicy installPolicy;
    // Read only when timing.flags advertises BootTimingInstallAccess.
    BootInstallAccess installAccess;
    // Read only when timing.flags advertises BootTimingInstallStorage.
    BootInstallStorage installStorage;
    // Read only when timing.flags advertises BootTimingInstallRecoveryLog.
    BootInstallRecoveryLog installRecoveryLog;
    // Read only when timing.flags advertises BootTimingVerifiedKernel.
    alignas(8) BootVerifiedKernel verifiedKernel;
    // Read only when timing.flags advertises BootTimingSmbios (loaders built
    // from main since 12 Dec; the frozen generic Dell loader never sets it).
    BootSmbios smbios;
    // Read only with BootTimingVolumeKey. No key bytes in this handoff.
    BootVolumeKeyRef volumeKey;
    // Read only with BootTimingTpmContext (appended 13 Dec).
    alignas(8) BootTpmContext tpmContext;
};

// Size of the handoff every version-5 loader provides; never read past it
// unless BootHasTiming() says the appended block exists.
constexpr uint64_t BootProtocolV5Size = __builtin_offsetof(BootProtocol, timing);
static_assert(BootProtocolV5Size == 152, "version-5 BootProtocol layout changed (152 bytes in every older loader)");
static_assert(__builtin_offsetof(BootProtocol, guardSlot) == 208);
static_assert(__builtin_offsetof(BootProtocol, bootStick) == 256);
static_assert(__builtin_offsetof(BootProtocol, featureFiles) == 368);
static_assert(__builtin_offsetof(BootProtocol, bootCatalog) == 17584);
static_assert(__builtin_offsetof(BootProtocol, volumeKey) >= __builtin_offsetof(BootProtocol, smbios) + sizeof(BootSmbios),
              "volumeKey (bit 17) is appended after smbios");

inline bool BootHasTiming(const BootProtocol* p)
{
    return p && p->version >= 5 && p->extensions == BootExtensionTimingMagic;
}
inline bool BootHasVerifiedKernel(const BootProtocol* p)
{
    constexpr uint32_t flags = BootTimingValid | BootTimingVerifiedKernel;
    return BootHasTiming(p) && p->magic == BootProtocolMagic &&
           (p->timing.flags & flags) == flags && BootVerifiedKernelValid(p->verifiedKernel);
}
inline bool BootHasSmbios(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingSmbios) && p->smbios.entryPhysical &&
           (p->smbios.major == 2 || p->smbios.major == 3) && !p->smbios.reserved;
}
inline bool BootHasVolumeKey(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingVolumeKey);
}
inline bool BootHasTpmContext(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingTpmContext) &&
           p->tpmContext.version == BootTpmContextVersion && p->tpmContext.bytes == sizeof(BootTpmContext) &&
           p->tpmContext.eventCount <= BootTpmContextEvents;
}
inline bool BootIsHeadless(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingHeadless);
}

inline bool BootHasBootStick(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingBootStick);
}

inline bool BootFeatureSafeRequested(const BootProtocol* p)
{
    return BootHasBootStick(p) && (p->timing.flags & BootTimingFeatureSafe);
}

inline bool BootHasFeatureFiles(const BootProtocol* p)
{
    return BootHasBootStick(p) && (p->timing.flags & BootTimingFeatureFiles) &&
           p->bootStick.volumeValid == 1 &&
           (p->bootStick.set == 1 ||
            (p->bootStick.set == 4 && (p->timing.flags & BootTimingCatalog)));
}

inline bool BootHasGuardSlot(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingGuardSlot) &&
           p->guardSlot.generation && p->guardSlot.slot < 3 && !p->guardSlot.reserved;
}

inline bool BootHasInstallVolumes(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingInstallVolumes) &&
           !(p->timing.flags & BootTimingRecovery) && BootInstallVolumesValid(p->installVolumes);
}

inline bool BootHasInstallPolicy(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingInstallPolicy) &&
           BootHasInstallVolumes(p) && BootInstallPolicyValid(p->installPolicy);
}

inline bool BootHasInstallAccess(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingInstallAccess) &&
           BootHasInstallPolicy(p) && BootInstallAccessValid(p->installAccess, p->installVolumes);
}

inline bool BootHasInstallStorage(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingInstallStorage) &&
           BootInstallStorageValid(p->installStorage) &&
           ((p->timing.flags & BootTimingRecovery) ||
            (BootHasInstallVolumes(p) && BootInstallStorageEspMatches(p->installStorage, p->installVolumes)));
}

inline bool BootHasInstallRecoveryLog(const BootProtocol* p)
{
    return BootHasTiming(p) && (p->timing.flags & BootTimingInstallRecoveryLog) &&
           (p->timing.flags & BootTimingRecovery) && BootHasInstallStorage(p) &&
           BootInstallRecoveryLogValid(p->installRecoveryLog);
}

constexpr bool BootEfiRuntimeCodeContains(const MemoryDescriptor* map, uint32_t count, uint64_t address)
{
    if (!map || !address || count > 4096) return false;
    for (uint32_t i=0; i<count; ++i) {
        const auto& d=map[i];
        if ((d._reserved & (BootMemoryEfiRuntime|BootMemoryEfiRuntimeCode)) !=
            (BootMemoryEfiRuntime|BootMemoryEfiRuntimeCode)) continue;
        if (!d.pageCount || d.pageCount > (~uint64_t{0}-d.physicalStart)/4096) continue;
        if (address >= d.physicalStart && address-d.physicalStart < d.pageCount*4096) return true;
    }
    return false;
}

} // namespace brook
