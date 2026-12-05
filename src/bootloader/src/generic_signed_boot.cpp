#include "generic_signed_boot.h"
#include "boot_payload.h"
#include "console.h"
#include "fs.h"
#include "memory.h"
#include "generic_sata_path.h"
#include "update/signed_boot_pair.h"
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>

namespace brook::bootloader {
namespace {
using namespace install_boot;

struct FileBuffer {
    EFI_BOOT_SERVICES* services;
    uint8_t* data = nullptr;
    UINTN size = 0;

    ~FileBuffer() {
        if (data) FreePages(services, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data), size);
    }
    void Read(EFI_HANDLE image, const char16_t* path, UINTN limit, FileReadState* state = nullptr) {
        data = ReadFile(image, services, path, &size, limit, 0, state);
    }
    uint8_t* Release() {
        auto* owned = data;
        data = nullptr;
        return owned;
    }
};

struct SlotFiles {
    const char16_t* name;
    const char16_t* manifest;
    const char16_t* kernel;
    const char16_t* initrd;
};

constexpr SlotFiles Files(Slot slot) {
    switch (slot) {
    case Slot::A: return {u"A", u"BROOK\\SLOTS\\A\\PAIR.SIG",
                          u"BROOK\\SLOTS\\A\\KERNEL.ELF", u"BROOK\\SLOTS\\A\\INITRD.IMG"};
    case Slot::B: return {u"B", u"BROOK\\SLOTS\\B\\PAIR.SIG",
                          u"BROOK\\SLOTS\\B\\KERNEL.ELF", u"BROOK\\SLOTS\\B\\INITRD.IMG"};
    case Slot::Recovery: return {u"Recovery", u"BROOK\\RECOVERY\\PAIR.SIG",
                                 u"BROOK\\RECOVERY\\KERNEL.ELF", u"BROOK\\RECOVERY\\INITRD.IMG"};
    default: return {};
    }
}

struct ReleasePin {
    uint8_t key[32]{};

    constexpr explicit ReleasePin(const char (&hex)[65]) {
        for (size_t i = 0; i < sizeof(key); ++i)
            key[i] = static_cast<uint8_t>((detail::Hex(hex[2 * i]) << 4) + detail::Hex(hex[2 * i + 1]));
    }
};
constexpr ReleasePin PublicKey(BROOK_GENERIC_BOOT_PUBLIC_KEY);

const char16_t* ConfigError(Error error) {
    switch (error) {
    case Error::TooLarge:
    case Error::LineTooLong: return u"size limit exceeded";
    case Error::InvalidCharacter: return u"invalid character";
    case Error::ExpectedAssignment: return u"expected key=value";
    case Error::UnknownField: return u"unknown field";
    case Error::InvalidValue: return u"invalid value";
    case Error::DuplicateField: return u"duplicate field";
    case Error::MissingField: return u"missing required field";
    case Error::ConflictingFields: return u"conflicting fields";
    case Error::TooManyAccessVolumes: return u"too many volumes in access list";
    case Error::ExpectedVersion: return u"version=1 must precede sections";
    case Error::ExpectedSection: return u"expected a section";
    case Error::UnknownSection: return u"unknown section";
    case Error::DuplicateSection: return u"duplicate section";
    case Error::TooManyOperators: return u"too many operator keys";
    case Error::RestrictedSystemVolume: return u"access list restricts a system volume";
    default: return u"invalid config";
    }
}

void ReportConfigError(const char16_t* name, const Result& parsed) {
    ConsolePrint(name);
    if (parsed.line) {
        ConsolePrint(u":");
        ConsolePrintDec(parsed.line);
    }
    ConsolePrint(u": ");
    ConsolePrint(ConfigError(parsed.error));
    ConsolePrintLine(u"; selecting signed recovery.");
}

bool ReadActualEsp(EFI_HANDLE image, EFI_BOOT_SERVICES* services, BootInstallStorage& layout) {
    if (!image || !services || !services->HandleProtocol || !services->LocateDevicePath) return false;
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID pathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_GUID blockGuid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* loaded = nullptr;
    EFI_DEVICE_PATH_PROTOCOL* raw = nullptr;
    EFI_BLOCK_IO_PROTOCOL* block = nullptr;
    if (EFI_ERROR(services->HandleProtocol(image, &loadedGuid, reinterpret_cast<void**>(&loaded))) ||
        !loaded || !loaded->DeviceHandle) return false;
    if (EFI_ERROR(services->HandleProtocol(loaded->DeviceHandle, &pathGuid, reinterpret_cast<void**>(&raw))) ||
        EFI_ERROR(services->HandleProtocol(loaded->DeviceHandle, &blockGuid, reinterpret_cast<void**>(&block))) ||
        !block || !block->Media || !block->Media->MediaPresent || !block->Media->LogicalPartition ||
        block->Media->LastBlock == ~uint64_t{0}) return false;
    const auto* path = reinterpret_cast<const uint8_t*>(raw);
    const uint32_t bytes = RecoveryFirmwarePathBytes(path);
    if (!bytes) return false;
    // This code runs once during the single-threaded EFI entry. Use static
    // scratch to avoid placing a full, bounded firmware path on its stack.
    static uint8_t snapshot[4096];
    for (uint32_t i = 0; i < bytes; ++i) snapshot[i] = path[i];
    GenericSataPath sata{};
    if (!ParseGenericSataPath(snapshot, bytes, sata) || block->Media->LastBlock + 1 != sata.esp.sectors)
        return false;

    EFI_GUID pciGuid = EFI_PCI_IO_PROTOCOL_GUID;
    EFI_HANDLE controller = nullptr;
    auto* remaining = reinterpret_cast<EFI_DEVICE_PATH_PROTOCOL*>(snapshot);
    if (EFI_ERROR(services->LocateDevicePath(&pciGuid, &remaining, &controller)) ||
        !controller || remaining != reinterpret_cast<EFI_DEVICE_PATH_PROTOCOL*>(snapshot + sata.sataOffset))
        return false;
    EFI_PCI_IO_PROTOCOL* pci = nullptr;
    if (EFI_ERROR(services->HandleProtocol(controller, &pciGuid, reinterpret_cast<void**>(&pci))) ||
        !pci || !pci->GetLocation) return false;
    UINTN segment = 0, bus = 0, device = 0, function = 0;
    if (EFI_ERROR(pci->GetLocation(pci, &segment, &bus, &device, &function)) ||
        segment > 0xffff || bus > 0xff || device != sata.device || function != sata.function)
        return false;

    BootInstallStorage candidate{};
    candidate.version = BootInstallStorageVersion;
    candidate.size = sizeof(candidate);
    candidate.flags = BootInstallStorageSata;
    candidate.espStartLba = sata.esp.first;
    candidate.espSectors = sata.esp.sectors;
    candidate.espBlockSize = block->Media->BlockSize;
    candidate.espPartitionNumber = sata.esp.partitionNumber;
    for (unsigned i = 0; i < 16; ++i) candidate.espPartUuid[i] = sata.esp.guid[i];
    candidate.segment = static_cast<uint16_t>(segment);
    candidate.bus = static_cast<uint8_t>(bus);
    candidate.device = sata.device;
    candidate.function = sata.function;
    candidate.port = sata.port;
    if (!BootInstallStorageValid(candidate)) return false;
    layout = candidate;
    return true;
}

bool ReadInstallConfig(EFI_HANDLE image, EFI_BOOT_SERVICES* services, Config& config) {
    FileBuffer file{services};
    FileReadState state{};
    file.Read(image, u"BROOK.CFG", MaxConfigBytes, &state);
    if (state == FileReadState::Missing || state == FileReadState::Failed) {
        ConsolePrintLine(state == FileReadState::Missing
            ? u"BROOK.CFG missing; selecting signed recovery."
            : u"BROOK.CFG could not be read within its size limit; selecting signed recovery.");
        return false;
    }
    const auto parsed = ParseConfig(file.data ? reinterpret_cast<const char*>(file.data) : "", file.size, config);
    if (parsed.status == Status::Valid) return true;
    ReportConfigError(u"BROOK.CFG", parsed);
    return false;
}

bool AnchorVolumes(const BootInstallStorage& storage, const Volumes& config,
                   BootInstallVolumes& layout) {
    static_assert(MaxVolumeLabel == BootInstallMaxLabelBytes);
    BootInstallVolumes candidate{};
    if (!BootInstallUuidEqual(storage.espPartUuid, config.esp.bytes)) {
        ConsolePrintLine(u"BROOK.CFG ESP does not match the loaded-image partition; selecting signed recovery.");
        return false;
    }
    candidate.version = BootInstallVolumesVersion;
    candidate.size = sizeof(candidate);
    candidate.flags = BootInstallVolumesEspAnchor;
    candidate.espStartLba = storage.espStartLba;
    candidate.espSectors = storage.espSectors;
    candidate.espBlockSize = storage.espBlockSize;
    candidate.espPartitionNumber = storage.espPartitionNumber;
    candidate.dataMatch = config.dataMatch == DataMatch::PartUuid
        ? BootInstallDataMatch::PartUuid : BootInstallDataMatch::Label;
    for (unsigned i = 0; i < 16; ++i) {
        candidate.espPartUuid[i] = storage.espPartUuid[i];
        candidate.dataPartUuid[i] = config.dataUuid.bytes[i];
    }
    for (unsigned i = 0; i < sizeof(candidate.dataLabel); ++i)
        candidate.dataLabel[i] = config.dataLabel[i];
    if (!BootInstallVolumesValid(candidate)) {
        ConsolePrintLine(u"Volume handoff failed validation; selecting signed recovery.");
        return false;
    }
    layout = candidate;
    return true;
}

template<typename Policy>
void CopyOperators(const Config& config, Policy& policy) {
    static_assert(MaxOperators == BootInstallMaxOperators);
    policy.operatorCount = config.operatorCount;
    for (unsigned i = 0; i < policy.operatorCount; ++i)
        for (unsigned j = 0; j < sizeof(policy.operatorKeys[i]); ++j)
            policy.operatorKeys[i][j] = config.operators[i].bytes[j];
}

BootInstallPolicy NormalizePolicy(const Config& config) {
    BootInstallPolicy policy{};
    policy.version = BootInstallPolicyVersion;
    policy.size = sizeof(policy);
    policy.scheduler = config.scheduler == Scheduler::Rr
        ? BootInstallScheduler::Rr : BootInstallScheduler::Eevdf;
    CopyOperators(config, policy);
    return policy;
}

const char16_t* RejectedManifest(ManifestError error) {
    switch (error) {
    case ManifestError::Signature: return u"invalid signature";
    case ManifestError::Format: return u"invalid manifest format";
    case ManifestError::Role: return u"manifest role does not match this slot";
    case ManifestError::Bounds: return u"payload length out of bounds";
    case ManifestError::Inventory: return u"invalid install inventory digest";
    default: return u"manifest missing, unreadable, or wrong size";
    }
}

bool LoadPair(EFI_HANDLE image, EFI_BOOT_SERVICES* services, Slot slot,
              uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd, UINTN& initrdSize) {
    const auto files = Files(slot);
    if (!files.name) return false;
    ConsolePrint(u"Brook signed slot ");
    ConsolePrint(files.name);
    ConsolePrint(u": ");
    FileBuffer record{services};
    record.Read(image, files.manifest, PairManifestBytes);
    VerifiedPair pair;
    const auto error = VerifiedPair::Read(record.data, record.size, slot, PublicKey.key, pair);
    if (error != ManifestError::None) {
        ConsolePrintLine(RejectedManifest(error));
        return false;
    }

    // Full reads with the authenticated sizes as allocation caps. A file
    // smaller than the signed size fails Verify, as does changed content.
    FileBuffer code{services}, root{services};
    code.Read(image, files.kernel, pair.KernelSize());
    root.Read(image, files.initrd, pair.InitrdSize());
    if (pair.Verify(code.data, code.size, root.data, root.size) != PayloadError::None) {
        ConsolePrintLine(u"verified manifest does not admit the kernel/initrd files");
        return false;
    }
    // The signed pair covered the exact stored wrapper before expansion is
    // called. The wrapper uses this target's release pin for its own header.
    if (pair.InitrdCompressed() &&
        (!ExpandBootPayload(services, root.data, root.size, BootPayloadKind::Initrd, PairInitrdMax) ||
         !PairInitrdRawImage(root.data, root.size))) {
        ConsolePrintLine(u"verified INITRD wrapper did not expand to a boot image");
        return false;
    }
    kernelSize = code.size;
    initrdSize = root.size;
    kernel = code.Release();
    initrd = root.Release();
    ConsolePrintLine(u"verified");
    return true;
}
} // namespace

bool LoadGenericSignedBoot(EFI_HANDLE image, EFI_BOOT_SERVICES* services, bool requestRecovery,
                           uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd,
                           UINTN& initrdSize, bool& recovery, BootInstallVolumes& volumes,
                           BootInstallPolicy& policy, BootInstallAccess& access,
                           BootInstallStorage& storage, BootInstallRecoveryLog& recoveryLog) {
    volumes = {};
    policy = {};
    access = {};
    storage = {};
    recoveryLog = {};
    BootInstallStorage observed{};
    const bool haveStorage = ReadActualEsp(image, services, observed);
    if (!haveStorage)
        ConsolePrintLine(u"Loaded-image disk is not an unambiguous direct SATA GPT partition; selecting signed recovery without a storage anchor.");
    Config config{};
    BootInstallVolumes layout{};
    const bool anchored = haveStorage && ReadInstallConfig(image, services, config) &&
                          AnchorVolumes(observed, config.volumes, layout);
    const BootInstallAccess stagedAccess{
        BootInstallAccessVersion, sizeof(BootInstallAccess), 0, config.access, {}
    };
    const bool haveLayout = anchored && BootInstallAccessValid(stagedAccess, layout);
    if (anchored && !haveLayout)
        ConsolePrintLine(u"Access handoff failed validation; selecting signed recovery.");
    const Slots slots = haveLayout && !requestRecovery ? config.slots : Slots{};
    if (slots.trial != Slot::None)
        ConsolePrintLine(u"Trial skipped until boot attempts can be recorded.");
    const auto order = ChooseBootOrder(slots, false);
    for (size_t i = 0; i < order.count; ++i) {
        const auto slot = order.attempts[i];
        if (LoadPair(image, services, slot, kernel, kernelSize, initrd, initrdSize)) {
            recovery = slot == Slot::Recovery;
            if (haveStorage) storage = observed;
            if (!recovery) {
                volumes = layout;
                policy = NormalizePolicy(config);
                access = stagedAccess;
            } else if (haveLayout && config.operatorCount) {
                recoveryLog.version = BootInstallRecoveryLogVersion;
                recoveryLog.size = sizeof(recoveryLog);
                CopyOperators(config, recoveryLog);
            }
            return true;
        }
    }
    return false;
}

} // namespace brook::bootloader
