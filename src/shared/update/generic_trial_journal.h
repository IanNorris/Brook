#pragma once

#include "guard_slot_health.h"
#include "install_boot_config.h"
#include "../boot_protocol/boot_install_storage.h"

namespace brook::install_boot {

enum class GenericTrialResult { Ready, Consumed, Unavailable };

inline bool GenericTrialEspDigest(const BootInstallStorage& esp, uint8_t (&digest)[32]) {
    if (!BootInstallStorageValid(esp) || esp.espBlockSize != GuardSlotSectorBytes)
        return false;
    constexpr char domain[] = "Brook generic trial ESP v1";
    uint8_t wire[24]{};
    BrookUpdatePut64(wire, esp.espStartLba);
    BrookUpdatePut64(wire + 8, esp.espSectors);
    BrookUpdatePut32(wire + 16, esp.espBlockSize);
    BrookUpdatePut32(wire + 20, esp.espPartitionNumber);
    BrookSha256 hash;
    BrookShaInit(&hash);
    BrookShaAdd(&hash, reinterpret_cast<const uint8_t*>(domain), sizeof(domain));
    BrookShaAdd(&hash, esp.espPartUuid, sizeof(esp.espPartUuid));
    BrookShaAdd(&hash, wire, sizeof(wire));
    BrookShaFinish(&hash, digest);
    return true;
}

// Legacy recovery can read around one torn bank. Generic trial permission is
// stricter: an unreadable/corrupt bank may contain evidence of a prior attempt.
template<class Io>
struct StrictGenericTrialIo {
    Io& disk;
    const uint8_t (&digest)[32];
    bool valid = true;

    bool read(unsigned bank, uint8_t* data) {
        if (!valid || !disk.read(bank, data)) return valid = false;
        GuardSlotHealth health{};
        const auto kind = GuardSlotDecode(data, digest, health);
        valid = kind == GuardSlotRecordKind::Blank || kind == GuardSlotRecordKind::Valid;
        return valid;
    }
    bool write(unsigned bank, const uint8_t* data) { return valid && disk.write(bank, data); }
    bool flush() { return valid && disk.flush(); }
};

template<class Io>
GenericTrialResult GenericTrialState(Io& io, const uint8_t (&digest)[32], const Slots& slots,
                                    GuardSlotJournal& journal) {
    if (!slots.trialId || !detail::IsAB(slots.confirmed) || !detail::IsAB(slots.trial) ||
        !detail::Consistent(slots))
        return GenericTrialResult::Unavailable;
    StrictGenericTrialIo<Io> strict{io, digest};
    if (!GuardSlotRead(strict, digest, journal) || !strict.valid)
        return GenericTrialResult::Unavailable;
    const unsigned slot = slots.trial == Slot::A ? 0 : 1;
    return journal.health.slots[slot].generation >= slots.trialId
        ? GenericTrialResult::Consumed : GenericTrialResult::Ready;
}

template<class Io>
bool PersistGenericTrial(Io& io, const uint8_t (&digest)[32], const Slots& slots,
                         const uint8_t (&manifestId)[32]) {
    GuardSlotJournal journal;
    if (GenericTrialState(io, digest, slots, journal) != GenericTrialResult::Ready)
        return false;
    BootGuardSlot key{};
    key.generation = slots.trialId;
    key.slot = slots.trial == Slot::A ? 0 : 1;
    for (unsigned i = 0; i < sizeof(key.selectorDigest); ++i)
        key.selectorDigest[i] = manifestId[i];
    if (!GuardSlotStart(journal.health, key))
        return false;
    StrictGenericTrialIo<Io> strict{io, digest};
    return GuardSlotWrite(strict, digest, journal.health) && strict.valid;
}

} // namespace brook::install_boot
