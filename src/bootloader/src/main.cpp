#include <Uefi.h>
#include "console.h"
#include "boot_splash.h"
#include "brook_boot_logo_data.h"
#include "graphics.h"
#include "memory.h"
#include "firmware_runtime_cache.h"
#include "acpi.h"
#include "elf_loader.h"
#if defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
#include "generic_signed_boot.h"
#else
#include "boot_payload.h"
#include "config.h"
#if defined(BROOK_BOOT_ENCRYPTION_KEY)
#include "boot_encryption.h"
#endif
#if defined(BROOK_BOOT_ENCRYPTION_VOLUME_V1)
#include "boot_volume_console.h"
#include "boot_volume_unlock.h"
#include "update/stick_slots.h"
#endif
#include "volume_key_descriptor.h"
#include "fs.h"
#include "update_slots.h"
#include "stick_sets.h"
#include "update/stick_slots.h"
#include "boot_catalog_load.h"
#include "loader_breadcrumb_efi.h"
#endif
#include "paging.h"
#include "boot_protocol/boot_protocol.h"
#if defined(BROOK_EFI_BOOT_INVENTORY)
#include "boot_variable_inventory.h"
#endif
#if defined(BROOK_GUARD_CHECK_DATA)
#include "recovery_firmware_discovery.h"
static bool ConfiguredDataIsClean(EFI_HANDLE image,EFI_BOOT_SERVICES* services) {
    brook::bootloader::RecoveryDiskIdentity id{};
    const char* input=BROOK_GUARD_IDENTITY;uint8_t* fields[]={id.diskGuid,id.dataGuid,id.fsUuid};
    for(unsigned field=0;field<3;++field)for(unsigned i=0;i<16;++i) {
        unsigned value=0;
        for(unsigned j=0;j<2;++j) {const char c=*input++;value=value*16+(c<='9'?c-'0':c-'a'+10);}
        fields[field][i]=static_cast<uint8_t>(value);
    }
    id.dataFirst=BROOK_GUARD_DATA_FIRST;id.dataSectors=BROOK_GUARD_DATA_SECTORS;
    return brook::bootloader::RecoveryInspectFirmwareDisk(image,services,id)==brook::bootloader::RecoveryDiskState::Clean;
}
#endif

static inline uint64_t ReadTsc()
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

#if defined(BROOK_BOOT_ENCRYPTION_VOLUME_V1)
// TPM diagnostic for the operator and LOADER.TXT (tpm=...). Returns false when
// no TPM step ran (nothing to report).
static bool ReportTpmDiagnostic(EFI_SYSTEM_TABLE* system, const brook::bootloader::TpmDiagnostic& tpm,
                                const char16_t* before = u"TPM: ", const char16_t* after = u"")
{
    using namespace brook::bootloader;
    if (!tpm.unlockRan && !tpm.resealRan) return false;
    char ascii[200];
    const uint32_t n = FormatTpmDiagnostic(tpm, ascii, sizeof(ascii));
    BreadcrumbTpm(ascii);
    char16_t wide[sizeof(ascii)];
    for (uint32_t i = 0; i <= n; ++i) wide[i] = char16_t(ascii[i]);
    BootVolumeMessage(system, before);
    BootVolumeMessage(system, wide);
    BootVolumeMessage(system, after);
    BootVolumeMessage(system, u"\r\n");
    return true;
}

// Option C context of the unlocked volume (handed off with the key only).
static brook::BootTpmContext g_tpmContext{};
static bool g_tpmContextValid = false;

static EFI_PHYSICAL_ADDRESS PrepareVolumeKey(EFI_HANDLE image, EFI_SYSTEM_TABLE* system,
    const brook::boot_encryption::Authorization& authorization, uint64_t kernel, UINTN kernelPages,
    uint64_t initrd, UINTN initrdBytes, const brook::Framebuffer& framebuffer)
{
    using namespace brook;
    using namespace brook::bootloader;
    if (!authorization.AllowsVolumeKeyHandoff()) return 0;
    auto* bs = system->BootServices;
    EFI_PHYSICAL_ADDRESS page = BootVolumeKeyLimit - 1;
    if (bs->AllocatePages(AllocateMaxAddress, EfiLoaderData, 1, &page) != EFI_SUCCESS) return 0;
    const auto disjoint = [page](uint64_t base, uint64_t size) {
        return !size || (size <= ~uint64_t{0} - base &&
                         (base >= page + BootVolumeKeyPageBytes || base + size <= page));
    };
    if (!ValidVolumeKeyPage(page) || kernelPages > ~uint64_t{0} / BootVolumeKeyPageBytes ||
        !disjoint(kernel, kernelPages * BootVolumeKeyPageBytes) || !disjoint(initrd, initrdBytes) ||
        !disjoint(framebuffer.physicalBase, uint64_t(framebuffer.stride) * framebuffer.height)) {
        bs->FreePages(page, 1);
        return 0;
    }
    WipeVolumeKeyPage(page);
    BootUnlockedVolume volume;
    const auto result = UnlockRtxBootVolume(image, system, authorization, volume);
    if (!WriteBootVolumeKeyRecord(reinterpret_cast<uint8_t*>(page), volume)) {
        if (result.status == BootVolumeStatus::ResealFailed) {
            using Step = tpm2::ResealStep;
            const bool uncertain = result.reseal == Step::OtherCopyWrite || result.reseal == Step::OtherCopyFlush ||
                result.reseal == Step::SelectedCopyWrite || result.reseal == Step::SelectedCopyFlush;
            BootVolumeMessage(system, uncertain ? u"Volume locked: TPM slot write or flush was uncertain.\r\n"
                                                : u"Volume locked: TPM slot refresh failed.\r\n");
        } else if (result.status == BootVolumeStatus::CapFailed) {
            BootVolumeMessage(system, u"Volume locked: TPM cap could not be confirmed.\r\n");
        } else {
            ConsolePrintLine(u"Brook boot encryption: volume locked");
        }
        // Say why, keep it in LOADER.TXT (volume=...), and give the operator
        // time to read it unless they skipped the prompt themselves.
        const char16_t* why = result.reason ? result.reason : u"Encrypted volume stays locked.\r\n";
        BootVolumeMessage(system, u"Volume locked: ");
        BootVolumeMessage(system, why);
        ReportTpmDiagnostic(system, result.tpm);
        BreadcrumbVolume(why);
        if (result.status != BootVolumeStatus::Cancelled) {
            BootVolumeMessage(system, u"Press any key to continue booting without the volume (60 s).\r\n");
            BootVolumeWaitKey(system, 60);
        }
        bs->FreePages(page, 1);
        return 0;
    }

    g_tpmContext = volume.TpmContext();
    g_tpmContextValid = (g_tpmContext.flags & BootTpmPcrsValid) != 0;
    if (!result.humanAuthenticated) {
        ConsolePrintLine(u"Brook boot encryption: unlocked by TPM");
        ReportTpmDiagnostic(system, result.tpm);
        BreadcrumbVolume(u"unlocked by TPM");
    } else if (ResealFailedBeforeWrite(result.reseal)) {
        // T2f: nothing was written; the human unlock stands. Say exactly why
        // the TPM-only slot is missing and give the operator time to read it.
        ReportTpmDiagnostic(system, result.tpm,
                            result.tpm.unlockRan ? u"TPM-only slot not resealed (" : u"TPM-only slot not enrolled (",
                            result.recoveryKey ? u"); volume unlocked by recovery key"
                                               : u"); volume unlocked by passphrase");
        BreadcrumbVolume(result.recoveryKey ? u"unlocked by recovery key; TPM-only slot not written"
                                            : u"unlocked by passphrase; TPM-only slot not written");
        BootVolumeMessage(system, u"Press any key to continue booting (30 s).\r\n");
        BootVolumeWaitKey(system, 30);
    } else if (result.reseal == tpm2::ResealStep::Complete) {
        ReportTpmDiagnostic(system, result.tpm);
        ConsolePrintLine(result.enrolled ? u"Brook boot encryption: unlocked by credential, TPM-only slot enrolled"
                                         : u"Brook boot encryption: unlocked by credential, TPM-only slot resealed");
        BreadcrumbVolume(result.enrolled ? u"unlocked by credential, TPM-only slot enrolled"
                                         : u"unlocked by credential, TPM-only slot resealed");
    } else {
        ReportTpmDiagnostic(system, result.tpm);
        ConsolePrintLine(u"Brook boot encryption: unlocked by credential, no TPM-only slot written");
        BreadcrumbVolume(u"unlocked by credential, no TPM-only slot written");
    }
    volume.Clear();
    return page;
}
#endif

// Decimal seconds with up to two fractional digits, e.g. "0.5", "2", "1.25".
static void PrintSeconds(uint32_t ms)
{
    using namespace brook::bootloader;
    ConsolePrintDec(ms / 1000);
    const uint32_t centis = (ms % 1000) / 10;
    if (!centis) return;
    char16_t frac[4] = {u'.', static_cast<char16_t>(u'0' + centis / 10),
                        static_cast<char16_t>(u'0' + centis % 10), 0};
    if (frac[2] == u'0') frac[2] = 0;
    ConsolePrint(frac);
}

extern "C" EFI_STATUS EFIAPI EfiMain(EFI_HANDLE imageHandle, EFI_SYSTEM_TABLE* systemTable)
{
    using namespace brook::bootloader;
    brook::BootTiming timing{};
    timing.loaderEntryTsc = ReadTsc();

    // Config first (file reads only, no console output before ConsoleInit), then the
    // breadcrumb before any console or display call: a hung boot that never reaches it
    // hung in firmware POST. Breadcrumbs and the headless fallback are RTX stick-set
    // behaviour (STICK_SETS=1); other images keep the previous loader behaviour.
#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    LoadConfig(imageHandle, systemTable->BootServices);
    if (g_bootConfig.stickSets) BreadcrumbEntry(imageHandle, systemTable->BootServices);
    const bool debugText = g_bootConfig.debugText;
    const uint32_t requestedWidth = g_bootConfig.displayWidth, requestedHeight = g_bootConfig.displayHeight;
#else
    constexpr bool debugText = false;
    constexpr uint32_t requestedWidth = 0, requestedHeight = 0;
#endif
    ConsoleInit(systemTable->ConOut);
    ConsoleSetQuiet(true);
#if defined(BROOK_EFI_BOOT_INVENTORY)
    SaveBootVariableInventory(imageHandle,systemTable);
#endif

    // --- Config (loaded above) ---
    ConsoleSetQuiet(!debugText);
#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    ConsolePrintLine(u"Brook UEFI: configuration loaded");
#endif

    // --- Graphics ---
    brook::Framebuffer framebuffer{};
    if (!GraphicsInit(systemTable->BootServices, framebuffer, requestedWidth, requestedHeight))
    {
        // No display attached (e.g. the KVM is on another machine): the firmware publishes
        // no GOP. Boot headless on a reserved RAM surface instead of halting; the kernel
        // sees BootTimingHeadless and leaves the display engine alone.
#if defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
        if (!HeadlessFramebuffer(systemTable->BootServices, framebuffer))
            Halt(EFI_UNSUPPORTED, u"No GOP framebuffer available");
        timing.flags |= brook::BootTimingHeadless;
#else
        if (!g_bootConfig.stickSets || !HeadlessFramebuffer(systemTable->BootServices, framebuffer))
            Halt(EFI_UNSUPPORTED, u"No GOP framebuffer available");
        timing.flags |= brook::BootTimingHeadless;
        BreadcrumbHeadless(framebuffer.width, framebuffer.height);
#endif
    }
    auto splash=[&](unsigned percent,bool full=false){
        brook::DrawBootSplash(reinterpret_cast<uint32_t*>(framebuffer.physicalBase),
            framebuffer.width,framebuffer.height,framebuffer.stride/4,
            g_bootLogoData,g_bootLogoWidth,g_bootLogoHeight,percent,full,
            framebuffer.format==brook::PixelFormat::Rgb8);
    };
    splash(1,true);
    ConsolePrintLine(u"Brook UEFI: framebuffer ready");

    // --- ACPI ---
    brook::AcpiInfo acpi{};
    if (!AcpiInit(systemTable, acpi))
    {
        Halt(EFI_NOT_FOUND, u"ACPI 2.0 not found");
    }
    // SMBIOS is optional (DMI identity for the kernel's platform quirks).
    brook::BootSmbios smbios{};
    const bool haveSmbios = SmbiosInit(systemTable, smbios);
    splash(2);
    ConsolePrintLine(u"Brook UEFI: ACPI located; reading kernel");
#if BROOK_UPDATE_KERNEL_MAX > BROOK_UPDATE_LEGACY_KERNEL_MAX
    ConsolePrintLine(BROOK_UPDATE_UTF16_LITERAL(BROOK_UPDATE_KERNEL_16M_MARKER));
#endif

    // Kept in loader data so optional blobs do not enlarge the firmware stack.
    static brook::BootProtocol bootProtocol{};

    // --- Load kernel ---
    UINTN kernelFileSize = 0;
    uint8_t* kernelData = nullptr;
    uint8_t* initrdData = nullptr;
    UINTN initrdFileSize = 0;
    bool recoveryRequested = false;
#if defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    constexpr uint32_t waitMs = 4000;
    constexpr bool featureSafePrompt = false;
#else
    bool featureSafe = false;
    const bool featureSafePrompt = g_bootConfig.stickSets;
    const uint32_t waitMs = g_bootConfig.recoveryMenu ? g_bootConfig.recoveryMenuMs : 0;
#endif
#if defined(BROOK_RECOVERY_GUARD_REQUIRED)
    // This build variant always checks before considering any normal A/B or
    // legacy payload, regardless of BROOK.CFG. A failed check can only enter
    // the independently verified recovery pair.
    bool guardDenied = !RecoveryGuardAllowsNormal(imageHandle,systemTable->BootServices,BROOK_GUARD_IDENTITY);
#if defined(BROOK_GUARD_CHECK_DATA)
    if(!guardDenied)guardDenied=!ConfiguredDataIsClean(imageHandle,systemTable->BootServices);
#endif
    if (guardDenied) recoveryRequested = true;
#endif
    if (!recoveryRequested && systemTable->ConIn && waitMs) {
        timing.waitConfiguredMs = waitMs;
        ConsoleSetQuiet(false);
        ConsolePrint(featureSafePrompt
            ? u"Press F5 for recovery or F8 for feature safe mode; boot continues in "
            : u"Press F5 for Brook recovery; normal boot continues in ");
        PrintSeconds(waitMs);
        ConsolePrintLine(u" s.");
        ConsoleSetQuiet(!debugText);
        timing.waitStartTsc = ReadTsc();
        // Poll in 10 ms steps so short waits stay close to the configured length.
        for (uint32_t elapsed = 0; elapsed < waitMs; elapsed += 10) {
            EFI_INPUT_KEY key{};
            EFI_STATUS status=systemTable->ConIn->ReadKeyStroke(systemTable->ConIn,&key);
            if (!EFI_ERROR(status)) {
                ++timing.waitKeyCount;
                timing.waitLastKey = key.ScanCode | (static_cast<uint32_t>(key.UnicodeChar) << 16);
            }
            if (!EFI_ERROR(status) && key.ScanCode==SCAN_F5) {
                recoveryRequested=true;timing.flags|=brook::BootTimingWaitKey;break;
            }
#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
            if (status == EFI_SUCCESS && featureSafePrompt && key.ScanCode==SCAN_F8) {
                featureSafe=true;break;
            }
#endif
            systemTable->BootServices->Stall(10000);
        }
        timing.waitEndTsc = ReadTsc();
        timing.flags |= brook::BootTimingWaitRan;
    }
#if defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    bool recoveryLoaded = false;
    ConsoleSetQuiet(false);
    if (!LoadGenericSignedBoot(imageHandle, systemTable->BootServices, recoveryRequested, kernelData,
                               kernelFileSize, initrdData, initrdFileSize, recoveryLoaded,
                               bootProtocol.installVolumes, bootProtocol.installPolicy,
                               bootProtocol.installAccess, bootProtocol.installStorage,
                               bootProtocol.installRecoveryLog, bootProtocol.verifiedKernel))
        Halt(EFI_SECURITY_VIOLATION, u"No signed Brook pair verified; use a signed recovery USB.");
    timing.flags |= recoveryLoaded ? brook::BootTimingRecovery
                                   : brook::BootTimingInstallVolumes | brook::BootTimingInstallPolicy |
                                     brook::BootTimingInstallAccess;
    if (brook::BootInstallStorageValid(bootProtocol.installStorage))
        timing.flags |= brook::BootTimingInstallStorage;
    if (recoveryLoaded && brook::BootInstallRecoveryLogValid(bootProtocol.installRecoveryLog))
        timing.flags |= brook::BootTimingInstallRecoveryLog;
    if (brook::BootVerifiedKernelValid(bootProtocol.verifiedKernel))
        timing.flags |= brook::BootTimingVerifiedKernel;
    ConsoleSetQuiet(!debugText);
#else
    bool updatePair = false;
    bool slotHealthRecovery = false;
    brook::BootGuardSlot selectedSlot{};
    brook::BootCatalogHandoff selectedCatalog{};
    if (!recoveryRequested && g_bootConfig.updateSlots) {
        const auto result = LoadBootCatalog(imageHandle, systemTable->BootServices, BootCatalogDell,
            kernelData, kernelFileSize, initrdData, initrdFileSize, selectedCatalog);
        updatePair = result == BootCatalogResult::Loaded;
        recoveryRequested = result == BootCatalogResult::Blocked;
    }
    if (!recoveryRequested && !updatePair && g_bootConfig.updateSlots) {
        const char* identity = nullptr;
#if defined(BROOK_RECOVERY_GUARD_REQUIRED)
        identity = BROOK_GUARD_IDENTITY;
#endif
        const auto selected = LoadUpdatePair(imageHandle, systemTable->BootServices,
            kernelData, kernelFileSize, initrdData, initrdFileSize, selectedSlot, identity);
        updatePair = selected == UpdatePairResult::Loaded || selected == UpdatePairResult::Previous;
        recoveryRequested = selected == UpdatePairResult::RecoveryRequired;
#if defined(BROOK_RECOVERY_GUARD_REQUIRED)
        // This path is skipped after a failed disk guard or an F5 request.
        slotHealthRecovery = recoveryRequested && !guardDenied;
#endif
        if (selected == UpdatePairResult::Previous) {
            ConsoleSetQuiet(false);
            ConsolePrint(u"Brook guard fallback generation ");
            ConsolePrintDec(selectedSlot.generation);
            ConsolePrint(u" slot ");
            ConsolePrintDec(selectedSlot.slot);
            ConsolePrintLine(u" verified");
            ConsoleSetQuiet(!debugText);
        }
    }
    brook::BootStick bootStick{};
    bool stickSet = false, catalogActive = false;
    if (!recoveryRequested && !updatePair && g_bootConfig.stickSets) {
        const auto result = LoadBootCatalog(imageHandle, systemTable->BootServices, BootCatalogRtx,
            kernelData, kernelFileSize, initrdData, initrdFileSize, selectedCatalog, &catalogActive);
        if (result == BootCatalogResult::Loaded) {
            FillStickVolume(imageHandle, systemTable->BootServices, bootStick);
            // Old kernels can mount the system volume but cannot write legacy slots.
            bootStick.set = 4;
            bootStick.trial = selectedCatalog.trial ? 1 : 0;
            for (unsigned i = 0; i < 32; ++i) {
                bootStick.kernelSha256[i] = selectedCatalog.kernelSha256[i];
                bootStick.initrdSha256[i] = selectedCatalog.initrdSha256[i];
            }
            stickSet = updatePair = true;
        } else if (result == BootCatalogResult::Absent) {
            bool stickRequired = false;
            stickSet = updatePair = LoadStickSet(imageHandle, systemTable->BootServices,
                kernelData, kernelFileSize, initrdData, initrdFileSize, bootStick, stickRequired);
            if (!stickSet && stickRequired)
                Halt(EFI_SECURITY_VIOLATION, u"No verified boot stick fallback");
        } else {
            Halt(EFI_SECURITY_VIOLATION, u"No verified pair in the boot catalog");
        }
        ConsoleSetQuiet(!debugText);
    }
    if (recoveryRequested) {
        ConsoleSetQuiet(false);
#if defined(BROOK_RECOVERY_GUARD_REQUIRED)
        if (guardDenied) ConsolePrintLine(u"Recovery required; normal boot blocked.");
#endif
        ConsolePrintLine(u"Recovery selected; verifying payload.");
        ConsoleSetQuiet(!debugText);
    }
#if defined(BROOK_GUARD_ALTERNATE_RECOVERY)
    if (recoveryRequested) updatePair = LoadAlternateRecoveryPair(imageHandle,
        systemTable->BootServices, kernelData, kernelFileSize, initrdData, initrdFileSize);
#endif
    if (recoveryRequested && !updatePair) updatePair = LoadRecoveryPair(imageHandle,
        systemTable->BootServices, kernelData, kernelFileSize, initrdData, initrdFileSize);
    if (recoveryRequested && updatePair) {
        timing.flags |= brook::BootTimingRecovery;
        ConsoleSetQuiet(false);
        ConsolePrintLine(u"Brook SSD recovery payload verified");
        ConsoleSetQuiet(!debugText);
    }
    if (recoveryRequested && !updatePair) {
        ConsoleSetQuiet(false);
        if (slotHealthRecovery && LoadEmergencyUpdatePair(imageHandle, systemTable->BootServices,
                kernelData, kernelFileSize, initrdData, initrdFileSize, selectedSlot)) {
            updatePair = true;
            timing.flags |= brook::BootTimingGuardEmergency;
            ConsolePrint(u"Brook guard emergency generation ");
            ConsolePrintDec(selectedSlot.generation);
            ConsolePrint(u" slot ");
            ConsolePrintDec(selectedSlot.slot);
            ConsolePrintLine(u" verified; SSD recovery unavailable.");
            ConsoleSetQuiet(!debugText);
        } else {
            Halt(EFI_NOT_FOUND, u"Recovery payload invalid or missing; use a recovery USB.");
        }
    }
    if (!updatePair) {
        kernelData = ReadFile(imageHandle, systemTable->BootServices, g_bootConfig.target, &kernelFileSize);
        if (BootCompressed(kernelData, kernelFileSize) &&
            (g_bootConfig.updateSlots || g_bootConfig.stickSets ||
             !ExpandBootPayload(systemTable->BootServices, kernelData, kernelFileSize,
                                BootPayloadKind::Kernel, BROOK_UPDATE_KERNEL_MAX)))
            Halt(EFI_SECURITY_VIOLATION, u"Compressed kernel verification failed");
    }
    if (kernelData == nullptr)
    {
        Halt(EFI_NOT_FOUND, u"Kernel not found");
    }
#if defined(BROOK_BOOT_ENCRYPTION_KEY)
    // Recovery and configured-file fallback never acquire an authorization.
    const auto encryption = stickSet && !recoveryRequested
        ? ReadRtxEncryptionAuthorization(imageHandle, systemTable->BootServices, bootStick, selectedCatalog)
        : brook::boot_encryption::Authorization{};
    ConsolePrintLine(encryption.Authorized() ? u"Brook boot encryption: pair authorized"
                                             : u"Brook boot encryption: locked");
#endif
#endif
    splash(3);

    EFI_PHYSICAL_ADDRESS kernelPhysBase = 0;
    UINTN kernelPhysPages = 0;
    KernelEntryFn kernelVirtualEntry = LoadKernelElf(
        systemTable->BootServices, kernelData, kernelFileSize, kernelPhysBase, kernelPhysPages);
    splash(4);
    ConsolePrint(u"Brook UEFI: kernel loaded; entry ");
    ConsolePrintHex(reinterpret_cast<UINT64>(kernelVirtualEntry));
    ConsolePrintLine(u"");

    // Free the temporary ELF file buffer (segments already copied out)
    FreePages(systemTable->BootServices,
        reinterpret_cast<EFI_PHYSICAL_ADDRESS>(kernelData), kernelFileSize);

#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    // --- Load initrd (optional in the legacy loader) ---
    if (!updatePair) {
        initrdData = ReadFile(imageHandle, systemTable->BootServices, u"INITRD.IMG", &initrdFileSize);
        if (BootCompressed(initrdData, initrdFileSize) &&
            (g_bootConfig.updateSlots || g_bootConfig.stickSets ||
             !ExpandBootPayload(systemTable->BootServices, initrdData, initrdFileSize,
                                BootPayloadKind::Initrd, BROOK_UPDATE_INITRD_MAX)))
            Halt(EFI_SECURITY_VIOLATION, u"Compressed initrd verification failed");
    }
#endif
    if (initrdData != nullptr)
    {
        ConsolePrintLine(u"Initrd loaded");
    }
    else
    {
        ConsolePrintLine(u"No initrd found (optional)");
    }

#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    if (stickSet && !recoveryRequested) {
        if (!(timing.flags & brook::BootTimingWaitRan) && systemTable->ConIn) {
            EFI_INPUT_KEY key{};
            const auto keyStatus=systemTable->ConIn->ReadKeyStroke(systemTable->ConIn,&key);
            featureSafe=keyStatus==EFI_SUCCESS && key.ScanCode==SCAN_F8;
        }
        if (featureSafe && bootStick.set == (BROOK_STICK_PREV | BROOK_STICK_MANAGED))
            timing.flags |= brook::BootTimingFeatureSafe;
        if (ReadStickFeatures(imageHandle,systemTable->BootServices,bootStick,featureSafe,bootProtocol.featureFiles,catalogActive))
            timing.flags |= brook::BootTimingFeatureFiles;
    }

    BreadcrumbKernel();   // last loader write; boot services end below
#endif
    // --- Allocate page table memory (must be before ExitBootServices) ---
    // Pass kernelPhysPages so AllocatePageTables can size the kernel PT pool.
    // It also scans the UEFI memory map internally to size the identity map.
    PageTableAllocation pageTableAlloc = AllocatePageTables(systemTable->BootServices, kernelPhysPages);
    splash(5);

    EFI_PHYSICAL_ADDRESS volumeKeyPage = 0;
    bool volumeKeyMarked = false;
#if defined(BROOK_BOOT_ENCRYPTION_VOLUME_V1)
    // Option B (13 Dec): a verified PREV/PREV2 fallback set carries its own
    // signed proof in its BROOK.CFG, so a fallback unlocks like the root set
    // (same loader, same PCR 4). Recovery and configured files never do.
    const unsigned stickSlot = bootStick.set & ~BROOK_STICK_MANAGED;
    const bool volumeKeyPrimary = selectedCatalog.id ? catalogActive
        : stickSlot == BROOK_STICK_ROOT || stickSlot == BROOK_STICK_PREV || stickSlot == BROOK_STICK_PREV2;
    if (volumeKeyPrimary) {
        volumeKeyPage = PrepareVolumeKey(imageHandle, systemTable, encryption,
            kernelPhysBase, kernelPhysPages, reinterpret_cast<uint64_t>(initrdData), initrdFileSize, framebuffer);
    }
#endif

    // Remember the physical entrypoint before leaving firmware. It is only
    // handed off if the final memory map identifies it as runtime code.
    const UINT64 efiResetSystem = systemTable->RuntimeServices
        ? reinterpret_cast<UINT64>(systemTable->RuntimeServices->ResetSystem) : 0;

    // --- Memory map (must be last thing before ExitBootServices) ---
    brook::MemoryDescriptor* memoryMap = nullptr;
    UINT32 memoryMapCount              = 0;
    UINTN mapKey = BuildMemoryMap(systemTable->BootServices, &memoryMap, &memoryMapCount,
                                  volumeKeyPage, &volumeKeyMarked);
    ConsolePrintLine(u"Memory map built");

    ConsolePrintLine(u"Brook UEFI: leaving firmware and entering kernel");

    // --- Exit boot services ---
    timing.exitBootServicesTsc = ReadTsc();
    EFI_STATUS status = systemTable->BootServices->ExitBootServices(imageHandle, mapKey);
    if (EFI_ERROR(status))
    {
        mapKey = BuildMemoryMap(systemTable->BootServices, &memoryMap, &memoryMapCount,
                                volumeKeyPage, &volumeKeyMarked);
        status = systemTable->BootServices->ExitBootServices(imageHandle, mapKey);
        if (EFI_ERROR(status))
        {
            WipeVolumeKeyPage(volumeKeyPage);
            Halt(status, u"ExitBootServices failed");
        }
    }
    if (volumeKeyPage && (!volumeKeyMarked || status != EFI_SUCCESS)) {
        WipeVolumeKeyPage(volumeKeyPage);
        volumeKeyMarked = false;
    }

    // No UEFI calls after ExitBootServices; capture the actual firmware page
    // mappings while its original CR3 is still active.
    const auto firmwareRuntimeCache = CaptureFirmwareRuntimeCache(memoryMap,memoryMapCount);

    // --- Build and activate page tables ---
    // After this, virtual 0xFFFFFFFF80000000 maps to kernelPhysBase.
    // Low memory 0-4GB is identity-mapped so bootloader code continues running.
    BuildPageTables(pageTableAlloc, kernelPhysBase, kernelPhysPages);
    LoadCR3(pageTableAlloc);

    // --- Build boot protocol ---
    // Loader data is identity mapped across the kernel jump.
    bootProtocol.magic          = brook::BootProtocolMagic;
    bootProtocol.version        = brook::BootProtocolVersion;
    bootProtocol.framebuffer    = framebuffer;
    bootProtocol.acpi           = acpi;
    bootProtocol.memoryMap      = memoryMap;
    bootProtocol.memoryMapCount = memoryMapCount;
    bootProtocol.kernelPhysBase  = kernelPhysBase;
    bootProtocol.kernelPhysPages = kernelPhysPages;
    bootProtocol.initrdPhysBase  = initrdData
        ? reinterpret_cast<uint64_t>(initrdData) : 0;
    bootProtocol.initrdSize      = initrdData ? initrdFileSize : 0;
    bootProtocol.efiResetSystemPhysical = brook::BootEfiRuntimeCodeContains(
        memoryMap, memoryMapCount, efiResetSystem) ? efiResetSystem : 0;
    bootProtocol.efiRuntimeCacheFingerprint = firmwareRuntimeCache.fingerprint.hash;
    bootProtocol.efiRuntimePat = firmwareRuntimeCache.pat;
    bootProtocol.efiRuntimePatSlots = firmwareRuntimeCache.fingerprint.slots;
    bootProtocol.efiRuntimeCacheValid = firmwareRuntimeCache.fingerprint.valid ? 1 : 0;
    bootProtocol.efiRuntimeMtrrFingerprint = firmwareRuntimeCache.mtrr;
    bootProtocol.efiRuntimeMtrrValid = firmwareRuntimeCache.mtrr ? 1 : 0;
    timing.flags |= brook::BootTimingValid;
#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)
    if (selectedSlot.generation) {
        timing.flags |= brook::BootTimingGuardSlot;
        bootProtocol.guardSlot = selectedSlot;
    }
    if (g_bootConfig.stickSets) {
        // Volume identity is reported even for a legacy-file boot.
        (void)stickSet;
        timing.flags |= brook::BootTimingBootStick | brook::BootTimingTrialKeep;
        bootProtocol.bootStick = bootStick;
    }
    if (selectedCatalog.id) {
        timing.flags |= brook::BootTimingCatalog;
        bootProtocol.bootCatalog = selectedCatalog;
    }
    if (volumeKeyMarked) {
        timing.flags |= brook::BootTimingVolumeKey;
        bootProtocol.volumeKey = {volumeKeyPage, brook::BootVolumeKeyPageBytes, 0};
#if defined(BROOK_BOOT_ENCRYPTION_VOLUME_V1)
        if (g_tpmContextValid) {
            timing.flags |= brook::BootTimingTpmContext;
            bootProtocol.tpmContext = g_tpmContext;
        }
#endif
    }
#endif
    if (haveSmbios) {
        timing.flags |= brook::BootTimingSmbios;
        bootProtocol.smbios = smbios;
    }
    timing.kernelJumpTsc = ReadTsc();
    bootProtocol.timing = timing;
    bootProtocol.extensions = brook::BootExtensionTimingMagic;

    // --- Jump to kernel at virtual address ---
    // Use inline asm to ensure SysV calling convention:
    // first argument (bootProtocol ptr) goes in RDI, not RCX.
    {
        void* entry    = reinterpret_cast<void*>(kernelVirtualEntry);
        void* protocol = &bootProtocol;
        asm volatile(
            "mov %1, %%rdi\n\t"
            "jmp *%0\n\t"
            :
            : "r"(entry), "r"(protocol)
            : "rdi"
        );
    }

    // Should never reach here
    for (;;) { __asm__ volatile("hlt"); }
}
