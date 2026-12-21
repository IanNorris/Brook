#include <array>
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string_view>
#include <vector>
#include <utility>
#include "generic_esp_fat.h"
#include "generic_esp_publication.h"
#include "fatfs_vfs.h"
#include "memory/virtual_memory.h"
#include "diskio.h"
#include "lz4.h"

using namespace brook;
using namespace brook::install_boot;
using namespace brook::install_boot::esp_update;

namespace {
constexpr char Prefix[] =
    "# exact bytes\r\nversion=1\n[volumes]\r\n"
    "esp=partuuid:01234567-89ab-cdef-0123-456789abcdef\r\n"
    "data=label:Brook Desktop\n[slots]\r\n";
constexpr char Suffix[] = "# keep this comment  \r\n[boot]\nscheduler=rr";
constexpr char ConfigPath[] = "0:/BROOK.CFG";
constexpr char NewPath[] = "0:/BROOK.NEW";
constexpr char BackupPath[] = "0:/BROOK.BAK";
constexpr char JournalPath[] = "0:/BROOK/STATE/TRIAL.BIN";
constexpr const char* paths[][3] = {
    {"0:/BROOK/SLOTS/A/KERNEL.ELF", "0:/BROOK/SLOTS/A/INITRD.IMG", "0:/BROOK/SLOTS/A/PAIR.SIG"},
    {"0:/BROOK/SLOTS/B/KERNEL.ELF", "0:/BROOK/SLOTS/B/INITRD.IMG", "0:/BROOK/SLOTS/B/PAIR.SIG"},
};
constexpr uint8_t FixturePublic[32]{42};
const Digest JournalDisk{{1}};
Digest journalDisk = JournalDisk;
std::vector<uint8_t> live, durable;
struct PendingWrite {
    size_t offset, bytes;
};
// Only successful buffered writes can make the live and durable images differ.
// Remember their spans until a successful flush or power cycle consumes them.
std::vector<PendingWrite> pendingWrites;
void CopyPendingWrites(std::vector<uint8_t>& destination, const std::vector<uint8_t>& source) {
    for (const auto& write : pendingWrites)
        std::memcpy(destination.data() + write.offset, source.data() + write.offset, write.bytes);
    pendingWrites.clear();
}
bool writeThrough = false, cut = false;
unsigned steps = 0, cutAt = 0;
BootInstallStorage testEsp{};
unsigned coordinatorMounts = 0;
bool coordinatorLocked = false;
uint8_t runningLabel = 0;
uint8_t* changeSourceAtMount = nullptr;

bool BeginMutation() {
    if (cut) return false;
    if (++steps == cutAt) {
        cut = true;
        return false;
    }
    return true;
}
bool Sync(void*) { return disk_ioctl(0, CTRL_SYNC, nullptr) == RES_OK; }

struct Pair {
    std::array<uint8_t, 8192> kernel{};
    std::array<uint8_t, 6144> capsule{};
    std::array<uint8_t, PairManifestBytes> record{};
    VerifiedPair verified{};
    Digest capsuleDigest{}, manifestDigest{};
    explicit Pair(uint8_t label) {
        const uint8_t ident[]{127,'E','L','F',2,1,1};
        std::memcpy(kernel.data(), ident, sizeof(ident));
        kernel[16]=2;kernel[18]=62;kernel[20]=1;kernel[52]=64;kernel[54]=56;kernel[56]=1;
        const uint64_t base = 0xffffffff80000000ULL;
        BrookUpdatePut64(kernel.data()+24, base);
        BrookUpdatePut64(kernel.data()+32, 64);
        auto* load = kernel.data()+64;
        BrookUpdatePut32(load, 1);
        BrookUpdatePut32(load+4, 5);
        BrookUpdatePut64(load+16, base);
        BrookUpdatePut64(load+32, kernel.size());
        BrookUpdatePut64(load+40, kernel.size());
        kernel.back() = label;
        std::memcpy(capsule.data(), BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES);
        capsule.back() = label;
        std::memcpy(record.data(), PairMagic, sizeof(PairMagic)-1);
        BrookUpdatePut32(record.data()+8, 1);
        BrookUpdatePut32(record.data()+12, PairInitrdLz4);
        BrookUpdatePut64(record.data()+16, kernel.size());
        BrookUpdatePut64(record.data()+24, capsule.size());
        BrookUpdateHash(kernel.data(), kernel.size(), record.data()+32);
        BrookUpdateHash(capsule.data(), capsule.size(), record.data()+64);
        record[96] = label;
        record[PairHeaderBytes] = 0x71; // Host-only authentication stub.
        assert(VerifiedPair::Read(record.data(), record.size(), Slot::A, FixturePublic, verified) ==
               ManifestError::None);
        BrookUpdateHash(capsule.data(), capsule.size(), capsuleDigest.bytes);
        BrookUpdateHash(record.data(), record.size(), manifestDigest.bytes);
    }
    VerifiedSite Site() const { return {verified, capsuleDigest}; }
    Candidate Input() const {
        return {Site(), {kernel.data(), kernel.size()}, {capsule.data(), capsule.size()},
                {record.data(), record.size()}};
    }
};

void Put(const char* path, const void* bytes, size_t n) {
    FIL file{};
    assert(f_open(&file, path, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    UINT done = 0;
    assert(f_write(&file, bytes, n, &done) == FR_OK && done == n);
    assert(f_close(&file) == FR_OK);
}
void PutText(const char* path, std::string_view bytes) { Put(path, bytes.data(), bytes.size()); }
void PutPair(unsigned slot, const Pair& pair) {
    Put(paths[slot][0], pair.kernel.data(), pair.kernel.size());
    Put(paths[slot][1], pair.capsule.data(), pair.capsule.size());
    Put(paths[slot][2], pair.record.data(), pair.record.size());
}
void PutJournal(const BootGuardSlot& key) {
    GuardSlotHealth health{};
    assert(GuardSlotStart(health, key));
    struct Journal {
        uint8_t raw[1024]{};
        bool read(unsigned bank, uint8_t* out) {
            std::memcpy(out, raw + bank * 512, 512);
            return true;
        }
        bool write(unsigned bank, const uint8_t* in) {
            std::memcpy(raw + bank * 512, in, 512);
            return true;
        }
        bool flush() { return true; }
    } journal;
    assert(GuardSlotWrite(journal, journalDisk.bytes, health));
    Put(JournalPath, journal.raw, sizeof(journal.raw));
}
std::string TextFor(std::string_view rows) { return std::string(Prefix) + std::string(rows) + Suffix; }
std::string GetText(const char* path) {
    FIL file{};
    if (f_open(&file, path, FA_READ) != FR_OK) return {};
    std::string result(f_size(&file), '\0');
    UINT done = 0;
    assert(f_read(&file, result.data(), result.size(), &done) == FR_OK && done == result.size());
    assert(f_close(&file) == FR_OK);
    return result;
}
struct Mounted {
    FATFS fs{};
    Mounted() { assert(f_mount(&fs,"0:",1)==FR_OK); }
    ~Mounted() { assert(f_mount(nullptr,"0:",0)==FR_OK); }
};
void Restore(const std::vector<uint8_t>& image, unsigned fault, bool through) {
    live = durable = image;
    pendingWrites.clear();
    steps = 0;
    cutAt = fault;
    cut = false;
    writeThrough = through;
}
void PowerCycle() {
    CopyPendingWrites(live, durable);
    cut = false;
    cutAt = 0;
}
bool SitePresent(FatBackend& io, Slot slot, const Pair& pair) {
    Scratch scratch{};
    return publish_detail::SameSite(io, slot, pair.verified, scratch);
}

unsigned StageMatrix(const std::vector<uint8_t>& initial, const Pair& oldA, const Pair& freshB, bool previous) {
    constexpr std::string_view confirmed = "confirmed=A\r\n";
    const auto oldCfg = TextFor(previous ? "confirmed=A\r\nprevious=B\r\n" : confirmed);
    const auto targetCfg = TextFor("confirmed=A\r\ntrial=B\r\ntrial-id=1\r\n");
    const auto baseCfg = TextFor(confirmed);
    const RunningSite running{Slot::A, oldA.manifestDigest};
    const auto op = [&](auto& io, Scratch& scratch) {
        return PublishStage(io, freshB.Input(), running, oldA.Site(), JournalDisk, scratch);
    };
    Restore(initial, 0, false);
    unsigned points = 0;
    {
        Mounted mount;
        FatBackend io("0:", Sync, nullptr);
        Scratch scratch{};
        const auto result = op(io, scratch);
        assert(result.status == PublishStatus::Published && result.slot == Slot::B && result.trialId == 1);
        assert(result.previousCleared == previous);
        assert(GetText(ConfigPath) == targetCfg && GetText(BackupPath) == baseCfg);
        assert(SitePresent(io, Slot::A, oldA) && SitePresent(io, Slot::B, freshB));
        points = steps;
    }
    unsigned recoveryWindows = 0;
    for (bool through : {false,true}) for (unsigned i=1;i<=points;++i) {
        Restore(initial, i, through);
        {
            Mounted mount;
            FatBackend io("0:", Sync, nullptr);
            Scratch scratch{};
            assert(op(io, scratch).status != PublishStatus::Published && cut);
        }
        PowerCycle();
        Mounted mount;
        FatBackend io("0:", Sync, nullptr);
        assert(SitePresent(io, Slot::A, oldA));
        const auto cfg = GetText(ConfigPath);
        assert(cfg.empty() || cfg == oldCfg || cfg == baseCfg || cfg == targetCfg);
        if (cfg == oldCfg && previous) assert(!SitePresent(io, Slot::B, freshB));
        if (cfg == targetCfg) assert(SitePresent(io, Slot::B, freshB));
        if (cfg.empty() && !GetText(NewPath).empty() && !GetText(BackupPath).empty())
            ++recoveryWindows;
    }
    assert(recoveryWindows);
    return points * 2;
}

unsigned ConfirmChecks(const std::vector<uint8_t>& initial, const Pair& oldA, const Pair& freshB) {
    Restore(initial, 0, false);
    const RunningSite fromB{Slot::B, freshB.manifestDigest};
    BootGuardSlot key{};
    key.slot = 1;
    key.generation = 1;
    std::memcpy(key.selectorDigest, freshB.manifestDigest.bytes, sizeof(key.selectorDigest));
    const auto trial = TextFor("confirmed=A\r\ntrial=B\r\ntrial-id=1\r\n");
    const auto confirmed = TextFor("confirmed=B\r\nprevious=A\r\n");
    auto confirm = [&](FatBackend& io) {
        Scratch scratch{};
        return PublishConfirm(io, freshB.Site(), fromB, key, JournalDisk, scratch);
    };
    {
        Mounted mount;
        FatBackend io("0:", Sync, nullptr);
        Scratch scratch{};
        assert(PublishStage(io, freshB.Input(), {Slot::A, oldA.manifestDigest}, oldA.Site(),
                            JournalDisk, scratch).status == PublishStatus::Published);
        PutJournal(key);
    }
    const auto prepared = durable;
    Restore(prepared, 0, false);
    unsigned points = 0;
    {
        Mounted mount;
        FatBackend io("0:", Sync, nullptr);
        Scratch scratch{};
        auto wrong = key;
        wrong.generation++;
        assert(PublishConfirm(io, freshB.Site(), fromB, wrong, JournalDisk, scratch).status ==
               PublishStatus::Refused);
        assert(confirm(io).status == PublishStatus::Published);
        assert(GetText(ConfigPath) == confirmed);
        points = steps;
        assert(confirm(io).status == PublishStatus::AlreadyConfirmed && points == steps);
        assert(SitePresent(io, Slot::A, oldA));
        auto corrupt = freshB.kernel;
        corrupt.back() ^= 1;
        Put(paths[1][0], corrupt.data(), corrupt.size());
        assert(confirm(io).status == PublishStatus::Refused);
    }
    for (bool through : {false,true}) for (unsigned i=1;i<=points;++i) {
        Restore(prepared, i, through);
        {
            Mounted mount;
            FatBackend io("0:", Sync, nullptr);
            assert(confirm(io).status != PublishStatus::Published && cut);
        }
        PowerCycle();
        Mounted mount;
        FatBackend io("0:", Sync, nullptr);
        assert(SitePresent(io, Slot::A, oldA) && SitePresent(io, Slot::B, freshB));
        const auto cfg = GetText(ConfigPath);
        assert(cfg.empty() || cfg == trial || cfg == confirmed);
    }
    return points * 2;
}

void ReadbackAndSpaceChecks(const std::vector<uint8_t>& initial, const Pair& oldA, const Pair& freshB) {
    Restore(initial, 0, false);
    Mounted mount;
    struct NoSpace : FatBackend {
        using FatBackend::FatBackend;
        bool Room(SiteFiles, size_t, size_t, size_t) { return false; }
    } noSpace("0:", Sync, nullptr);
    Scratch scratch{};
    const RunningSite fromA{Slot::A, oldA.manifestDigest};
    auto before = steps;
    assert(PublishStage(noSpace, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::NoSpace && steps == before);
    const auto previous = TextFor("confirmed=A\r\nprevious=B\r\n");
    assert(GetText(ConfigPath) == previous);
    FatBackend fat("0:", Sync, nullptr);
    auto corrupt = oldA.kernel;
    corrupt.back() ^= 1;
    Put(paths[0][0], corrupt.data(), corrupt.size());
    before = steps;
    assert(PublishStage(fat, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::Refused && steps == before);
    Put(paths[0][0], oldA.kernel.data(), oldA.kernel.size());

    struct BadPublishedCfg : FatBackend {
        using FatBackend::FatBackend;
        ReadStatus ReadSmall(File id, uint8_t* out, size_t cap, size_t& size) {
            const auto result = FatBackend::ReadSmall(id,out,cap,size);
            if (id == File::NewConfig && result == ReadStatus::Ok && size) out[0] = '?';
            return result;
        }
    } badReadback("0:", Sync, nullptr);
    const auto backup = GetText(BackupPath);
    assert(PublishStage(badReadback, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::ConfigUnchanged);
    assert(GetText(ConfigPath) == previous && GetText(BackupPath) == backup);

    struct LoseRoomAfterNeutral : FatBackend {
        using FatBackend::FatBackend;
        unsigned checks = 0;
        bool Room(SiteFiles files, size_t kernel, size_t capsule, size_t config) {
            return ++checks == 1 && FatBackend::Room(files, kernel, capsule, config);
        }
    } lost("0:", Sync, nullptr);
    const auto priorManifest = GetText(paths[1][2]);
    const auto result = PublishStage(lost, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch);
    assert(result.status == PublishStatus::NoSpace && result.previousCleared);
    assert(GetText(ConfigPath) == TextFor("confirmed=A\r\n") && GetText(paths[1][2]) == priorManifest);

}
void PolicyChecks(const std::vector<uint8_t>& initial, const Pair& oldA, const Pair& freshB) {
    Restore(initial, 0, false);
    Mounted mount;
    FatBackend io("0:", Sync, nullptr);
    Scratch scratch{};
    const RunningSite fromA{Slot::A, oldA.manifestDigest};
    PutText(ConfigPath, TextFor("confirmed=A\r\ntrial=B\r\ntrial-id=9\r\n"));
    auto before = steps;
    assert(PublishStage(io, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::Refused);
    assert(steps == before);
    BootGuardSlot consumed{};
    consumed.slot = 1;
    consumed.generation = 9;
    consumed.selectorDigest[0] = 1;
    PutJournal(consumed);
    const auto restaged = PublishStage(io, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch);
    assert(restaged.status == PublishStatus::Published && restaged.trialId == 10);
    assert(f_unlink(ConfigPath) == FR_OK);
    PutText(BackupPath, TextFor("confirmed=A\r\n"));
    PutText(NewPath, TextFor("confirmed=A\r\ntrial=B\r\ntrial-id=9\r\n"));
    const auto saved = GetText(BackupPath), prepared = GetText(NewPath);
    before = steps;
    assert(PublishStage(io, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::RecoverConfig);
    assert(GetText(BackupPath) == saved && GetText(NewPath) == prepared && steps == before);
    PutText(ConfigPath, "malformed");
    before = steps;
    assert(PublishStage(io, freshB.Input(), fromA, oldA.Site(), JournalDisk, scratch).status ==
           PublishStatus::RecoverConfig);
    assert(GetText(BackupPath) == saved && GetText(NewPath) == prepared && steps == before);
}
void CoordinatorChecks(const std::vector<uint8_t>& initial, const Pair& freshB) {
    Restore(initial, 0, false);
    auto kernel = freshB.kernel;
    std::array<uint8_t, 512> raw{};
    raw[510] = 0x55;
    raw[511] = 0xaa;
    std::array<uint8_t, BROOK_BOOT_COMPRESSED_PREFIX_BYTES + 1024> capsule{};
    auto* body = capsule.data() + BROOK_BOOT_COMPRESSED_PREFIX_BYTES;
    const int compressed = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()),
                                                reinterpret_cast<char*>(body), raw.size(), 1024);
    assert(compressed > 0);
    const size_t capsuleBytes = BROOK_BOOT_COMPRESSED_PREFIX_BYTES + compressed;
    std::memcpy(capsule.data(), BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES);
    BrookUpdatePut32(capsule.data() + 8, 2);
    BrookUpdatePut32(capsule.data() + 12, 1);
    BrookUpdatePut64(capsule.data() + 16, raw.size());
    BrookUpdatePut64(capsule.data() + 24, compressed);
    BrookUpdateHash(body, compressed, capsule.data() + 32);
    capsule[64] = 0x71;
    auto manifest = freshB.record;
    BrookUpdatePut64(manifest.data() + 24, capsuleBytes);
    BrookUpdateHash(capsule.data(), capsuleBytes, manifest.data() + 64);
    const StagePayload input{{kernel.data(), kernel.size()}, {capsule.data(), capsuleBytes},
                             {manifest.data(), manifest.size()}};
    const PublicationAdmission admitted{[](void*) { return true; }, [](void*) { return true; }, nullptr};
    assert(StageGenericEsp(0, input, admitted).publication.status == PublishStatus::Refused);
    assert(coordinatorMounts == 0 && initial == durable);
    testEsp.version = BootInstallStorageVersion;
    testEsp.size = sizeof(testEsp);
    testEsp.flags = BootInstallStorageSata;
    testEsp.espStartLba = 2048;
    testEsp.espSectors = live.size() / 512;
    testEsp.espPartUuid[0] = 1;
    testEsp.espBlockSize = 512;
    testEsp.espPartitionNumber = 1;
    assert(GenericTrialEspDigest(testEsp, journalDisk.bytes));
    runningLabel = 1;
    capsule[64] ^= 1;
    BrookUpdateHash(capsule.data(), capsuleBytes, manifest.data() + 64);
    assert(StageGenericEsp(0, input, admitted).publication.status == PublishStatus::Refused);
    assert(coordinatorMounts == 0 && initial == durable);
    capsule[64] ^= 1;
    BrookUpdateHash(capsule.data(), capsuleBytes, manifest.data() + 64);
    {
        Mounted mount;
        auto bad = manifest;
        bad[PairHeaderBytes] ^= 1;
        Put(paths[1][2], bad.data(), bad.size());
    }
    const auto badSite = durable;
    const auto ambiguous = StageGenericEsp(0, input, admitted);
    assert(ambiguous.publication.status == PublishStatus::Refused &&
           ambiguous.slotA == RunningPairMatch::MatchedProjection &&
           ambiguous.slotB == RunningPairMatch::BadManifest && badSite == durable);
    const auto uncertain = ReadGenericEspStatus(0);
    assert(uncertain.readable && uncertain.slots.confirmed == Slot::A && uncertain.running == Slot::None);
    assert(GuardSlotHasDigest(uncertain.slotAManifest) && !GuardSlotHasDigest(uncertain.slotBManifest));
    assert(badSite == durable);
    Restore(initial, 0, false);
    {
        const auto status = ReadGenericEspStatus(0);
        assert(status.readable && status.slots.confirmed == Slot::A && status.running == Slot::A);
        assert(GuardSlotHasDigest(status.slotAManifest) && GuardSlotHasDigest(status.slotBManifest));
        const PublicationAdmission denied{[](void*) { return false; }, admitted.start, nullptr};
        const auto before = coordinatorMounts;
        assert(StageGenericEsp(0, input, denied).publication.status == PublishStatus::Refused);
        assert(coordinatorMounts == before && initial == durable);
        bool once = false;
        const PublicationAdmission expireBeforeOpening{[](void* ctx) {
            auto& old = *static_cast<bool*>(ctx);
            return !std::exchange(old, true);
        }, admitted.start, &once};
        assert(StageGenericEsp(0, input, expireBeforeOpening).publication.status == PublishStatus::Refused);
        assert(coordinatorMounts == before && initial == durable);
        const PublicationAdmission cancelBeforeWrite{admitted.current, [](void*) { return false; }, nullptr};
        assert(StageGenericEsp(0, input, cancelBeforeWrite).publication.status == PublishStatus::Refused);
        assert(coordinatorMounts == before + 1 && initial == durable);
    }
    changeSourceAtMount = &kernel.back();
    const auto stage = StageGenericEsp(0, input, admitted);
    changeSourceAtMount = nullptr;
    assert(stage.publication.status == PublishStatus::Published && stage.publication.slot == Slot::B);
    assert(kernel.back() != freshB.kernel.back());
    BootGuardSlot consumed{};
    consumed.generation = stage.publication.trialId;
    consumed.slot = 1;
    BrookUpdateHash(manifest.data(), manifest.size(), consumed.selectorDigest);
    {
        Mounted mount;
        const auto installed = GetText(paths[1][0]);
        assert(installed.size() == freshB.kernel.size() &&
               std::memcmp(installed.data(), freshB.kernel.data(), installed.size()) == 0);
        PutJournal(consumed);
    }
    runningLabel = freshB.kernel.back();
    const auto beforeConfirm = durable;
    const PublicationAdmission cancelConfirm{admitted.current, [](void*) { return false; }, nullptr};
    assert(ConfirmGenericEsp(0, consumed, cancelConfirm).publication.status == PublishStatus::Refused);
    assert(beforeConfirm == durable);
    assert(ConfirmGenericEsp(0, consumed, admitted).publication.status == PublishStatus::Published);
    assert(ConfirmGenericEsp(0, consumed, admitted).publication.status == PublishStatus::AlreadyConfirmed);
    {
        Mounted mount;
        assert(GetText(ConfigPath) == TextFor("confirmed=B\r\nprevious=A\r\n"));
    }
    std::puts("GENERIC_ESP_COORDINATOR_PASS");
}
} // namespace

namespace brook {
bool BootTimingHandoffInstallStorage(BootInstallStorage* out) {
    if (!testEsp.version) return false;
    *out = testEsp;
    return true;
}
uint64_t DeviceGenericInventoryEpoch() { return 42; }
Device* DeviceGenericEspAlias(uint64_t epoch) {
    return epoch == 42 ? reinterpret_cast<Device*>(&testEsp) : nullptr;
}
Device* FatFsBoundDevice(uint8_t) { return nullptr; }
int FatFsGenericEspReadTransaction(uint8_t drive, Device* esp, uint64_t epoch,
                                   GenericEspFatOperation operation, void* context) {
    assert(drive == 0 && esp == DeviceGenericEspAlias(epoch) && !coordinatorLocked);
    coordinatorLocked = true;
    int result;
    {
        Mounted mounted;
        const auto before = durable;
        const auto writes = steps;
        result = operation("0:", context);
        assert(durable == before && steps == writes);
    }
    coordinatorLocked = false;
    return result;
}
int FatFsFlushDrive(uint8_t drive) { return drive == 0 && Sync(nullptr) ? 0 : -1; }
int FatFsGenericEspTransaction(uint8_t drive, Device* esp, uint64_t epoch, GenericEspFatOperation operation,
                               void* context) {
    assert(drive == 0 && esp == DeviceGenericEspAlias(epoch) && !coordinatorLocked);
    coordinatorLocked = true;
    ++coordinatorMounts;
    if (changeSourceAtMount) *changeSourceAtMount ^= 1;
    int result;
    {
        Mounted mounted;
        result = operation("0:", context);
        if (result == 0) result = FatFsFlushDrive(drive);
    }
    coordinatorLocked = false;
    return result;
}
VirtualAddress VmmAllocPages(uint64_t pages, uint64_t, MemTag, uint16_t) {
    assert(!coordinatorLocked);
    return VirtualAddress(reinterpret_cast<uintptr_t>(std::malloc(pages * 4096)));
}
void VmmFreePages(VirtualAddress address, uint64_t) {
    assert(!coordinatorLocked);
    std::free(reinterpret_cast<void*>(address.raw()));
}
namespace install_boot {
RunningPairVerdict VerifyGenericRunningPair(const RunningPairFile& file, const uint8_t (&key)[32],
                                           const uint8_t (&expected)[32], uint8_t*, size_t) {
    assert(coordinatorLocked);
    VerifiedPair pair{};
    if (VerifiedPair::Read(file.manifest.data, file.manifest.size, file.slot, key, pair) != ManifestError::None)
        return {RunningPairMatch::BadManifest};
    if (pair.Verify(file.kernel.data, file.kernel.size, file.initrd.data, file.initrd.size) != PayloadError::None)
        return {RunningPairMatch::BadPayload};
    RunningPairVerdict result{file.kernel.data[file.kernel.size - 1] == runningLabel ?
        RunningPairMatch::MatchedProjection : RunningPairMatch::DifferentImage};
    if (result.match == RunningPairMatch::MatchedProjection)
        std::memcpy(result.manifestId, expected, sizeof(result.manifestId));
    return result;
}
}
}

// Only the test fixture authenticates by marker. No signing material is used.
extern "C" int crypto_ed25519_check_strict(const uint8_t signature[64], const uint8_t key[32],
                                          const uint8_t*, size_t) {
    return signature[0] == 0x71 && key[0] == FixturePublic[0] ? 0 : -1;
}

extern "C" DSTATUS disk_initialize(BYTE drive) { return drive ? STA_NOINIT : 0; }
extern "C" DSTATUS disk_status(BYTE drive) { return drive ? STA_NOINIT : 0; }
extern "C" DRESULT disk_read(BYTE drive, BYTE* out, LBA_t lba, UINT count) {
    const size_t offset = size_t(lba) * 512, bytes = size_t(count) * 512;
    if (drive || cut || offset > live.size() || bytes > live.size()-offset) return RES_ERROR;
    std::memcpy(out, live.data()+offset, bytes);
    return RES_OK;
}
extern "C" DRESULT disk_write(BYTE drive, const BYTE* data, LBA_t lba, UINT count) {
    const size_t offset = size_t(lba) * 512, bytes = size_t(count) * 512;
    if (drive || offset > live.size() || bytes > live.size()-offset || !BeginMutation()) return RES_ERROR;
    std::memcpy(live.data()+offset, data, bytes);
    if (writeThrough) std::memcpy(durable.data()+offset, data, bytes);
    else pendingWrites.push_back({offset, bytes});
    return RES_OK;
}
extern "C" DRESULT disk_ioctl(BYTE drive, BYTE request, void* output) {
    if (drive) return RES_PARERR;
    if (request == CTRL_SYNC) {
        if (!BeginMutation()) return RES_ERROR;
        CopyPendingWrites(durable, live);
        return RES_OK;
    }
    if (request == GET_SECTOR_COUNT) *static_cast<LBA_t*>(output) = live.size()/512;
    else if (request == GET_SECTOR_SIZE) *static_cast<WORD*>(output) = 512;
    else if (request == GET_BLOCK_SIZE) *static_cast<DWORD*>(output) = 1;
    else return RES_PARERR;
    return RES_OK;
}
extern "C" DWORD get_fattime() { return (DWORD(46)<<25)|(DWORD(11)<<21)|(DWORD(11)<<16); }

namespace {
// Compare the optimized model against the original full-image copy rules at
// every operation. The sequence includes overlapping and disjoint writes,
// writes after sync, power loss before sync, and cuts on each write/flush.
void CheckDiskModel() {
    constexpr unsigned SectorBytes = 512, SectorCount = 8, Mutations = 6;
    const std::vector<uint8_t> initial(SectorBytes * SectorCount, 0x31);
    std::array<uint8_t, SectorBytes * 2> first{}, second{};
    first.fill(0x52);
    second.fill(0x73);
    for (bool through : {false, true}) for (unsigned fault = 0; fault <= Mutations; ++fault) {
        Restore(initial, fault, through);
        auto expectedLive = initial, expectedDurable = initial;
        unsigned expectedSteps = 0;
        bool expectedCut = false;
        unsigned expectedFault = fault;
        auto allowed = [&] {
            if (expectedCut) return false;
            if (++expectedSteps == expectedFault) {
                expectedCut = true;
                return false;
            }
            return true;
        };
        auto verify = [&] {
            assert(live == expectedLive && durable == expectedDurable);
            assert(cut == expectedCut && steps == expectedSteps);
            std::vector<uint8_t> readback(initial.size());
            const auto result = disk_read(0, readback.data(), 0, SectorCount);
            if (expectedCut) assert(result == RES_ERROR);
            else assert(result == RES_OK && readback == expectedLive);
        };
        auto write = [&](unsigned sector, unsigned count, const auto& source) {
            const auto success = allowed();
            if (success) {
                const auto offset = size_t(sector) * SectorBytes;
                const auto bytes = size_t(count) * SectorBytes;
                std::memcpy(expectedLive.data() + offset, source.data(), bytes);
                if (through) std::memcpy(expectedDurable.data() + offset, source.data(), bytes);
            }
            assert(disk_write(0, source.data(), sector, count) == (success ? RES_OK : RES_ERROR));
            verify();
        };
        auto flush = [&] {
            const auto success = allowed();
            if (success) expectedDurable = expectedLive;
            assert(disk_ioctl(0, CTRL_SYNC, nullptr) == (success ? RES_OK : RES_ERROR));
            verify();
        };
        write(1, 2, first);
        write(2, 2, second);
        flush();
        write(0, 1, second);
        flush();
        write(5, 2, first);
        PowerCycle();
        expectedLive = expectedDurable;
        expectedCut = false;
        expectedFault = 0;
        verify();
        write(7, 1, second);
        flush();
    }
    Restore({}, 0, false);
    std::puts("GENERIC_ESP_DISK_MODEL_PASS");
}
}

int main(int argc, char** argv) {
    assert(argc == 2);
    CheckDiskModel();
    std::ifstream file(argv[1], std::ios::binary);
    assert(file);
    live.assign(std::istreambuf_iterator<char>(file), {});
    durable = live;
    const Pair a(1), pastB(2), freshB(3);
    {
        Mounted mount;
        for (const auto* dir : {"0:/BROOK", "0:/BROOK/SLOTS", "0:/BROOK/STATE", "0:/BROOK/SLOTS/A", "0:/BROOK/SLOTS/B"})
            assert(f_mkdir(dir) == FR_OK);
        PutPair(0, a);
        PutPair(1, pastB);
        uint8_t blank[1024]{};
        Put(JournalPath, blank, sizeof(blank));
        PutText(ConfigPath, TextFor("confirmed=A\r\n"));
        PutText(BackupPath, TextFor("confirmed=B\r\n"));
    }
    const auto simple = durable;
    const auto simplePoints = StageMatrix(simple, a, freshB, false);
    Restore(simple, 0, false);
    {
        Mounted mount;
        PutText(ConfigPath, TextFor("confirmed=A\r\nprevious=B\r\n"));
    }
    const auto withPrevious = durable;
    const auto previousPoints = StageMatrix(withPrevious, a, freshB, true);
    const auto confirmPoints = ConfirmChecks(simple, a, freshB);
    PolicyChecks(simple, a, freshB);
    ReadbackAndSpaceChecks(withPrevious, a, freshB);
    CoordinatorChecks(simple, freshB);
    std::printf("GENERIC_ESP_PUBLISH_PASS ordinary_cuts=%u previous_cuts=%u confirm_cuts=%u\n",
                simplePoints, previousPoints, confirmPoints);
}
