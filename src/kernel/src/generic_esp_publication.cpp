#include "generic_esp_publication.h"
#include "generic_esp_fat.h"
#include "generic_running_pair_verify.h"
#include "boot_timing_runtime.h"
#include "device_storage_policy.h"
#include "fatfs_glue.h"
#include "fatfs_vfs.h"
#include "memory/virtual_memory.h"

inline void* operator new(size_t, void* address) noexcept { return address; }

namespace brook::install_boot::esp_update {
namespace {

struct ReleasePin {
    uint8_t bytes[32]{};
    constexpr bool Present() const {
        for (const auto byte : bytes) if (byte) return true;
        return false;
    }
};
#if defined(BROOK_GENERIC_UPDATE_PUBLIC_KEY)
constexpr ReleasePin DecodePin() {
    constexpr char hex[] = BROOK_GENERIC_UPDATE_PUBLIC_KEY;
    static_assert(sizeof(hex) == 65);
    ReleasePin pin{};
    for (unsigned i = 0; i < 32; ++i)
        pin.bytes[i] = uint8_t(detail::Hex(hex[2*i]) * 16 + detail::Hex(hex[2*i+1]));
    return pin;
}
constexpr auto Pin = DecodePin();
static_assert(Pin.Present(), "the configured generic update pin cannot be all zero");
#else
constexpr ReleasePin Pin{};
#endif

struct Workspace {
    Scratch publication;
    uint8_t expandedInitrd[PairInitrdMax];
    uint8_t kernel[PairKernelMax], capsule[PairInitrdMax], manifest[PairManifestBytes];
};

class Pages {
public:
    explicit Pages(size_t bytes) : pages_((bytes + 4095) / 4096),
                                  base_(VmmAllocPages(pages_, VMM_WRITABLE | VMM_NO_EXEC)) {}
    ~Pages() { if (base_) VmmFreePages(base_, pages_); }
    Pages(const Pages&) = delete;
    Pages& operator=(const Pages&) = delete;

    Workspace* Construct() const { return base_ ? new (reinterpret_cast<void*>(base_.raw())) Workspace : nullptr; }
private:
    uint64_t pages_;
    VirtualAddress base_;
};

struct Site {
    VerifiedPair pair;
    Digest capsuleHash;
    RunningPairVerdict verdict{RunningPairMatch::Unavailable};
    VerifiedSite Verified() const { return {pair, capsuleHash}; }
};

Site ReadSite(FatBackend& fat, Slot slot, Workspace& work) {
    Site result{};
    const auto paths = FilesFor(slot);
    size_t manifestBytes = 0, kernelBytes = 0, capsuleBytes = 0;
    if (fat.ReadSmall(paths.manifest, work.manifest, sizeof(work.manifest), manifestBytes) != ReadStatus::Ok)
        return result;
    if (VerifiedPair::Read(work.manifest, manifestBytes, slot, Pin.bytes, result.pair) != ManifestError::None) {
        result.verdict.match = RunningPairMatch::BadManifest;
        return result;
    }
    if (fat.ReadSmall(paths.kernel, work.kernel, result.pair.KernelSize(), kernelBytes) != ReadStatus::Ok ||
        fat.ReadSmall(paths.initrd, work.capsule, result.pair.InitrdSize(), capsuleBytes) != ReadStatus::Ok)
        return result;

    // Authenticate the exact bytes in the selected fixed path. The expected
    // manifest comes from this transaction's authenticated disk record, not
    // the caller or the mutable CFG selector.
    const RunningPairFile file{slot, {work.manifest,manifestBytes}, {work.kernel,kernelBytes},
                                    {work.capsule,capsuleBytes}};
    result.verdict = VerifyGenericRunningPair(file, Pin.bytes, result.pair.ManifestId(),
                                              work.expandedInitrd, sizeof(work.expandedInitrd));
    __builtin_memcpy(result.capsuleHash.bytes, result.pair.InitrdHash(), sizeof(result.capsuleHash.bytes));
    return result;
}

template<class Operation>
TrustedPublication RunOnEsp(uint8_t drive, Workspace& work, PublicationAdmission admission, Operation operation) {
    BootInstallStorage storage{};
    Digest disk{};
    const auto epoch = DeviceGenericInventoryEpoch();
    auto* esp = DeviceGenericEspAlias(epoch);
    if (!esp || !BootTimingHandoffInstallStorage(&storage) || !GenericTrialEspDigest(storage, disk.bytes) ||
        !admission.current(admission.context)) return {};
    struct Call {
        uint8_t drive;
        Workspace& work;
        Operation& operation;
        const Digest& disk;
        PublicationAdmission admission;
        TrustedPublication result{{PublishStatus::ReadFailed}};
    } call{drive, work, operation, disk, admission};
    const int finished = FatFsGenericEspTransaction(drive, esp, epoch,
        [](const char* volume, void* context) {
            auto& active = *static_cast<Call*>(context);
            FatBackend fat(volume, [](void* value) {
                return FatFsFlushDrive(static_cast<Call*>(value)->drive) == 0;
            }, &active);
            const auto a = ReadSite(fat, Slot::A, active.work);
            const auto b = ReadSite(fat, Slot::B, active.work);
            active.result.slotA = a.verdict.match;
            active.result.slotB = b.verdict.match;
            const auto slot = UniqueGenericRunningPair(a.verdict, b.verdict);
            if (slot == Slot::None || !active.admission.start(active.admission.context)) {
                active.result.publication = {PublishStatus::Refused};
                return -1;
            }
            const auto& site = slot == Slot::A ? a : b;
            RunningSite running{slot, {}};
            __builtin_memcpy(running.manifest.bytes, site.verdict.manifestId, sizeof(running.manifest.bytes));
            active.result.publication = active.operation(fat, active.disk, running, site.Verified());
            // Only a publication needs the enclosing transaction's final sync.
            return active.result.publication.status == PublishStatus::Published ? 0 : -1;
        }, &call);
    if (finished && call.result.publication.status == PublishStatus::Published)
        call.result.publication.status = PublishStatus::ConfigUncertain;
    return call.result;
}

bool Bounded(const StagePayload& input) {
    return input.kernel.bytes && input.kernel.size >= 64 && input.kernel.size <= PairKernelMax &&
           input.capsule.bytes && input.capsule.size > BROOK_BOOT_COMPRESSED_PREFIX_BYTES &&
           input.capsule.size <= PairInitrdMax && input.manifest.bytes && input.manifest.size == PairManifestBytes;
}
Buffer CopyResident(Buffer source, uint8_t*& output) {
    auto* start = output;
    __builtin_memcpy(start, source.bytes, source.size);
    output += source.size;
    return {start, source.size};
}

} // namespace

bool GenericEspPublicationConfigured() { return Pin.Present(); }

bool ValidateGenericEspManifest(Buffer manifest, uint64_t kernelBytes, uint64_t capsuleBytes)
{
    VerifiedPair pair{};
    return Pin.Present() &&
           VerifiedPair::Read(manifest.bytes, manifest.size, Slot::A, Pin.bytes, pair) == ManifestError::None &&
           pair.InitrdCompressed() && pair.KernelSize() == kernelBytes && pair.InitrdSize() == capsuleBytes;
}

uint8_t GenericEspFreeDrive() {
    for (uint8_t drive = FF_VOLUMES; drive > 1;) {
        --drive;
        if (drive <= 9 && !FatFsBoundDevice(drive)) return drive;
    }
    return 0xff;
}

TrustedEspStatus ReadGenericEspStatus(uint8_t drive) {
    if (!Pin.Present() || drive == 0xff) return {};
    const auto epoch = DeviceGenericInventoryEpoch();
    auto* esp = DeviceGenericEspAlias(epoch);
    if (!esp) return {};
    Pages pages(sizeof(Workspace));
    auto* work = pages.Construct();
    if (!work) return {};
    struct Call {
        Workspace& work;
        TrustedEspStatus status{};
    } call{*work};
    const int rc = FatFsGenericEspReadTransaction(drive, esp, epoch,
        [](const char* volume, void* context) {
            auto& active = *static_cast<Call*>(context);
            FatBackend fat(volume, nullptr, nullptr);
            const auto a = ReadSite(fat, Slot::A, active.work);
            const auto b = ReadSite(fat, Slot::B, active.work);
            active.status.slotA = a.verdict.match;
            active.status.slotB = b.verdict.match;
            const auto capture = [](const Site& site, uint8_t (&hash)[32]) {
                if (site.verdict.match == RunningPairMatch::MatchedProjection ||
                    site.verdict.match == RunningPairMatch::DifferentImage)
                    __builtin_memcpy(hash, site.pair.ManifestId(), sizeof(hash));
            };
            capture(a, active.status.slotAManifest);
            capture(b, active.status.slotBManifest);
            Config config{};
            size_t bytes = 0;
            const auto outcome = publish_detail::ReadConfig(fat, File::Config,
                active.work.publication.oldConfig, bytes, config);
            if (outcome != PublishStatus::Published) return 0;
            active.status.readable = true;
            active.status.slots = config.slots;
            active.status.running = UniqueGenericRunningPair(a.verdict, b.verdict);
            return 0;
        }, &call);
    return rc ? TrustedEspStatus{} : call.status;
}

TrustedPublication StageGenericEsp(uint8_t drive, StagePayload input, PublicationAdmission admission) {
    if (!Pin.Present() || !Bounded(input) || !admission.current || !admission.start ||
        !admission.current(admission.context)) return {};
    Pages pages(sizeof(Workspace) + input.kernel.size + input.capsule.size + input.manifest.size);
    auto* work = pages.Construct();
    if (!work) return {{PublishStatus::ReadFailed}};
    auto* tail = reinterpret_cast<uint8_t*>(work + 1);
    const auto kernel = CopyResident(input.kernel, tail);
    const auto capsule = CopyResident(input.capsule, tail);
    const auto manifest = CopyResident(input.manifest, tail);

    // A and B share the authenticated Normal role. No FAT write can start
    // until both signatures, stored payloads and expanded raw FAT marker pass.
    VerifiedPair pair{};
    RunningPairBytes raw{};
    if (VerifiedPair::Read(manifest.bytes, manifest.size, Slot::A, Pin.bytes, pair) != ManifestError::None ||
        !pair.InitrdCompressed() || pair.Verify(kernel.bytes, kernel.size, capsule.bytes, capsule.size) !=
        PayloadError::None ||
        DecodeVerifiedGenericInitrd({capsule.bytes, capsule.size}, true, Pin.bytes, work->expandedInitrd,
                                   sizeof(work->expandedInitrd), raw) != RunningPairMatch::MatchedProjection)
        return {};

    Digest capsuleHash{};
    BrookUpdateHash(capsule.bytes, capsule.size, capsuleHash.bytes);
    const Candidate candidate{{pair, capsuleHash}, kernel, capsule, manifest};
    return RunOnEsp(drive, *work, admission, [&](FatBackend& fat, const Digest& disk, const RunningSite& running,
                                     const VerifiedSite& confirmed) {
        return PublishStage(fat, candidate, running, confirmed, disk, work->publication);
    });
}

TrustedPublication ConfirmGenericEsp(uint8_t drive, const BootGuardSlot& identity,
                                    PublicationAdmission admission) {
    const BootGuardSlot expected = identity;
    if (!Pin.Present() || expected.slot >= 2 || !GuardSlotKeyValid(expected) ||
        !admission.current || !admission.start || !admission.current(admission.context)) return {};
    Pages pages(sizeof(Workspace));
    auto* work = pages.Construct();
    if (!work) return {{PublishStatus::ReadFailed}};
    return RunOnEsp(drive, *work, admission, [&](FatBackend& fat, const Digest& disk, const RunningSite& running,
                                     const VerifiedSite& site) {
        return PublishConfirm(fat, site, running, expected, disk, work->publication);
    });
}

} // namespace brook::install_boot::esp_update
