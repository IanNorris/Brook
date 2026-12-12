#pragma once

#include "generic_esp_update_plan.h"
#include "generic_trial_journal.h"
#include "signed_boot_pair.h"

namespace brook::install_boot::esp_update {

enum class File : uint8_t {
    Config, NewConfig, BackupConfig, Journal,
    KernelA, InitrdA, ManifestA, KernelB, InitrdB, ManifestB,
};
struct SiteFiles { File kernel, initrd, manifest; };
constexpr SiteFiles FilesFor(Slot slot) {
    return slot == Slot::A ? SiteFiles{File::KernelA, File::InitrdA, File::ManifestA} :
                            SiteFiles{File::KernelB, File::InitrdB, File::ManifestB};
}
struct Digest { uint8_t bytes[32]{}; };
struct Buffer { const uint8_t* bytes; size_t size; };
struct FileDigest { Digest hash{}; uint64_t bytes = 0; };
enum class ReadStatus : uint8_t { Ok, Missing, Invalid, IoError };

// Trusted internal inputs. The caller authenticates the Normal pair with
// the configured release pin, validates the capsule including its expanded
// raw boot sector, and measures the uniquely matching running site.
struct VerifiedSite { const VerifiedPair& pair; Digest verifiedCapsule; };
struct RunningSite { Slot slot; Digest manifest; };
struct Candidate { VerifiedSite site; Buffer kernel, capsule, manifest; };
struct Scratch {
    uint8_t oldConfig[MaxConfigBytes], newConfig[MaxConfigBytes], readback[MaxConfigBytes];
};
enum class PublishStatus : uint8_t {
    Refused, ReadFailed, NoSpace, SlotFailed, ConfigUnchanged,
    RecoverConfig, ConfigUncertain, Published, AlreadyConfirmed,
};
struct Publication {
    PublishStatus status;
    Slot slot = Slot::None;
    uint64_t trialId = 0;
    bool previousCleared = false;
};

namespace publish_detail {

inline bool Match(const Digest& actual, const uint8_t (&expected)[32]) {
    return BrookUpdateEqual(actual.bytes, expected, sizeof(actual.bytes));
}
inline bool SiteValid(const VerifiedSite& site) {
    return GuardSlotHasDigest(site.pair.InventoryHash()) && site.pair.InitrdCompressed() &&
           Match(site.verifiedCapsule, site.pair.InitrdHash());
}
inline bool CandidateValid(const Candidate& candidate) {
    const auto& pair = candidate.site.pair;
    const auto manifest = candidate.manifest;
    if (!SiteValid(candidate.site) || !manifest.bytes || manifest.size != PairManifestBytes ||
        pair.Verify(candidate.kernel.bytes, candidate.kernel.size,
                    candidate.capsule.bytes, candidate.capsule.size) != PayloadError::None) return false;
    Digest digest{};
    BrookUpdateHash(manifest.bytes, manifest.size, digest.bytes);
    return Match(digest, pair.ManifestId());
}

template<class Io>
bool SameFile(Io& io, File file, uint64_t bytes, const uint8_t (&hash)[32], Scratch& scratch) {
    FileDigest actual{};
    return io.Hash(file, bytes, scratch.readback, sizeof(scratch.readback), actual) &&
           actual.bytes == bytes && Match(actual.hash, hash);
}
template<class Io>
bool SameSite(Io& io, Slot slot, const VerifiedPair& pair, Scratch& scratch) {
    const auto files = FilesFor(slot);
    return SameFile(io, files.kernel, pair.KernelSize(), pair.KernelHash(), scratch) &&
           SameFile(io, files.initrd, pair.InitrdSize(), pair.InitrdHash(), scratch) &&
           SameFile(io, files.manifest, PairManifestBytes, pair.ManifestId(), scratch);
}

template<class Io>
PublishStatus ReadConfig(Io& io, File file, uint8_t (&data)[MaxConfigBytes], size_t& size, Config& parsed) {
    const auto status = io.ReadSmall(file, data, sizeof(data), size);
    if (status == ReadStatus::Missing || status == ReadStatus::Invalid) return PublishStatus::RecoverConfig;
    if (status != ReadStatus::Ok) return PublishStatus::ReadFailed;
    return ParseConfig(reinterpret_cast<const char*>(data), size, parsed).status == Status::Valid ?
        PublishStatus::Published : PublishStatus::RecoverConfig;
}

template<class Io>
bool ReadJournal(Io& io, const Digest& disk, GuardSlotHealth& health) {
    struct JournalIo {
        Io& io;
        bool read(unsigned bank, uint8_t* out) { return io.ReadBank(bank, out); }
    } backend{io};
    StrictGenericTrialIo<JournalIo> strict{backend, disk.bytes};
    GuardSlotJournal journal{};
    if (!GuardSlotHasDigest(disk.bytes) || !GuardSlotRead(strict, disk.bytes, journal) || !strict.valid)
        return false;
    health = journal.health;
    return true;
}

template<class Io>
bool SameConfig(Io& io, File file, const uint8_t* expected, size_t size, Scratch& scratch) {
    Config parsed{};
    size_t actual = 0;
    return ReadConfig(io, file, scratch.readback, actual, parsed) == PublishStatus::Published &&
           size == actual && BrookUpdateEqual(scratch.readback, expected, size);
}

template<class Io>
PublishStatus SwapConfig(Io& io, size_t oldSize, size_t size, Scratch& scratch) {
    if (!io.Write(File::NewConfig, {scratch.newConfig, size}) || !io.Sync() ||
        !SameConfig(io, File::NewConfig, scratch.newConfig, size, scratch) ||
        !io.RemoveIfPresent(File::BackupConfig))
        return PublishStatus::ConfigUnchanged;

    // The frozen loader selects signed Recovery when CFG is absent. Force
    // the previous contents durable in BAK before trying the final rename.
    if (!io.Move(File::Config, File::BackupConfig) || !io.Sync() ||
        !SameConfig(io, File::BackupConfig, scratch.oldConfig, oldSize, scratch) ||
        !io.Move(File::NewConfig, File::Config) || !io.Sync() ||
        !SameConfig(io, File::Config, scratch.newConfig, size, scratch))
        return PublishStatus::ConfigUncertain;
    return PublishStatus::Published;
}
inline size_t Rewrite(const Slots& slots, size_t oldSize, Scratch& scratch) {
    return RewriteSlots(reinterpret_cast<const char*>(scratch.oldConfig), oldSize,
        slots, reinterpret_cast<char*>(scratch.newConfig), sizeof(scratch.newConfig));
}

} // namespace publish_detail

template<class Io>
Publication PublishStage(Io& io, const Candidate& candidate, const RunningSite& running,
                         const VerifiedSite& confirmed, const Digest& journalDisk, Scratch& scratch) {
    using namespace publish_detail;
    Config config{};
    size_t oldSize = 0;
    const auto status = ReadConfig(io, File::Config, scratch.oldConfig, oldSize, config);
    if (status != PublishStatus::Published) return {status};
    if (!CandidateValid(candidate) || !detail::IsAB(running.slot) || !SiteValid(confirmed) ||
        !Match(running.manifest, confirmed.pair.ManifestId()))
        return {PublishStatus::Refused};
    GuardSlotHealth health{};
    if (!ReadJournal(io, journalDisk, health)) return {PublishStatus::ReadFailed};
    const auto plan = Stage(config.slots, running.slot, health);
    if (plan.decision != Decision::Publish ||
        !SameSite(io, running.slot, confirmed.pair, scratch))
        return {PublishStatus::Refused};
    const auto targetIndex = plan.slots.trial == Slot::A ? 0 : 1;
    if (config.slots.trialId && health.slots[targetIndex].generation < config.slots.trialId)
        return {PublishStatus::Refused};

    auto size = Rewrite(plan.slots, oldSize, scratch);
    if (!size) return {PublishStatus::Refused};
    const auto files = FilesFor(plan.slots.trial);
    const auto room = [&] { return io.Room(files, candidate.kernel.size, candidate.capsule.size, size); };
    if (!room()) return {PublishStatus::NoSpace};

    bool previousCleared = false;
    // A live previous reference can boot this inactive slot without consulting
    // the journal. Remove that reference before changing any of its files.
    if (config.slots.previous == plan.slots.trial) {
        const auto neutralSize = Rewrite({running.slot}, oldSize, scratch);
        if (!neutralSize) return {PublishStatus::Refused};
        if (!io.RoomConfig(neutralSize)) return {PublishStatus::NoSpace};
        const auto neutral = SwapConfig(io, oldSize, neutralSize, scratch);
        if (neutral != PublishStatus::Published) return {neutral};
        previousCleared = true;
        Config neutralConfig{};
        const auto current = ReadConfig(io, File::Config, scratch.oldConfig, oldSize, neutralConfig);
        if (current != PublishStatus::Published) return {current, Slot::None, 0, true};
        if (neutralConfig.slots.confirmed != running.slot ||
            neutralConfig.slots.previous != Slot::None || neutralConfig.slots.trial != Slot::None)
            return {PublishStatus::Refused, Slot::None, 0, true};
        size = Rewrite(plan.slots, oldSize, scratch);
        if (!size || !room()) return {PublishStatus::NoSpace, Slot::None, 0, true};
    }
    const uint8_t invalid[PairManifestBytes]{};
    Digest invalidHash{};
    BrookUpdateHash(invalid, sizeof(invalid), invalidHash.bytes);
    if (!io.Write(files.manifest, {invalid, sizeof(invalid)}) || !io.Sync() ||
        !SameFile(io, files.manifest, sizeof(invalid), invalidHash.bytes, scratch) ||
        !io.Write(files.kernel, candidate.kernel) || !io.Write(files.initrd, candidate.capsule) || !io.Sync() ||
        !io.Write(files.manifest, candidate.manifest) || !io.Sync() ||
        !SameSite(io, plan.slots.trial, candidate.site.pair, scratch))
        return {PublishStatus::SlotFailed, Slot::None, 0, previousCleared};
    return {SwapConfig(io, oldSize, size, scratch), plan.slots.trial, plan.slots.trialId, previousCleared};
}

template<class Io>
Publication PublishConfirm(Io& io, const VerifiedSite& site, const RunningSite& running,
                           const BootGuardSlot& expected, const Digest& journalDisk, Scratch& scratch) {
    using namespace publish_detail;
    Config config{};
    size_t oldSize = 0;
    const auto status = ReadConfig(io, File::Config, scratch.oldConfig, oldSize, config);
    if (status != PublishStatus::Published) return {status};
    if (!SiteValid(site) || !detail::IsAB(running.slot) ||
        !Match(running.manifest, site.pair.ManifestId()) ||
        !BrookUpdateEqual(running.manifest.bytes, expected.selectorDigest, sizeof(running.manifest.bytes)))
        return {PublishStatus::Refused};
    GuardSlotHealth health{};
    if (!ReadJournal(io, journalDisk, health)) return {PublishStatus::ReadFailed};
    const auto plan = Confirm(config.slots, running.slot, health, expected);
    if (plan.decision == Decision::Refused || !SameSite(io, running.slot, site.pair, scratch))
        return {PublishStatus::Refused};
    if (plan.decision == Decision::AlreadyConfirmed)
        return {PublishStatus::AlreadyConfirmed, running.slot, expected.generation};
    const auto size = Rewrite(plan.slots, oldSize, scratch);
    if (!size) return {PublishStatus::Refused};
    if (!io.RoomConfig(size)) return {PublishStatus::NoSpace};
    return {SwapConfig(io, oldSize, size, scratch), running.slot, expected.generation};
}

} // namespace brook::install_boot::esp_update
