#pragma once

#include "../../shared/brook_dell_update_protocol.h"
#include "update/bridge_v3.h"
#include "update/payload.h"

namespace brook {

// Typed intents are created only from a current, boot-bound operator command.
// The bulk operations share transport but never share Update authority.
enum class DellReceiverOperation : uint8_t { Update, BulkGet, BulkFrame };

struct DellReceiverTarget {
    const char* path = nullptr;
    uint8_t protocol = 0;
    uint8_t operation = 0;
    uint8_t pin = 0;
};

inline DellReceiverTarget DellReceiverTargetFor(DellReceiverOperation operation)
{
    switch (operation) {
    case DellReceiverOperation::Update: return {"/boot/HWDELLUP.ELF", BrookBridgeV3Update, 3, 0};
    case DellReceiverOperation::BulkGet: return {"/boot/HWBULK.ELF", BrookBridgeV3Bulk, 2, 1};
    case DellReceiverOperation::BulkFrame: return {"/boot/HWBULK.ELF", BrookBridgeV3Bulk, 4, 1};
    }
    return {};
}

// The retained FAT walk reports the directory's on-disk spelling. Some
// signed initrds use the uppercase short name, while others use lowercase.
inline bool DellReceiverPathMatches(const DellReceiverTarget& target, const char* resolved)
{
    if (!target.path || !resolved) return false;
    constexpr char fatParent[] = "/BOOT/";
    bool exact = true, uppercaseParent = true;
    for (unsigned i = 0; ; ++i) {
        exact &= resolved[i] == target.path[i];
        uppercaseParent &= resolved[i] == (i < sizeof(fatParent) - 1 ? fatParent[i] : target.path[i]);
        if (!resolved[i] || !target.path[i]) return exact || uppercaseParent;
    }
}

inline bool DellReceiverMetadataValid(uint32_t uid, uint32_t gid, uint32_t mode, uint64_t size)
{
    constexpr uint64_t limit = 4 * 1024 * 1024;
    return !uid && !gid && (mode & 0170022) == 0100000 && size && size <= limit;
}

struct DellReceiverProcess {
    uint64_t incarnation;
    uint64_t job;
    uint16_t pid;
    uint16_t leader;
    bool initialRoot;
};

struct DellReceiverCommandAdmission {
    uint64_t generation;
    uint8_t operation; // The authenticated primary command operation (1 = bound).
    uint8_t boot[16];
    uint8_t operatorId[32];

    bool BoundTo(const uint8_t (&currentBoot)[16]) const
    {
        if (operation != 1 || !generation || generation == ~uint64_t{0}) return false;
        bool nonzero = false;
        for (auto byte : boot) nonzero |= byte != 0;
        return nonzero && BrookUpdateEqual(boot, currentBoot, sizeof(boot));
    }
};

struct DellReceiverPin {
    uint8_t sha[32]{};
    uint64_t size = 0;

    bool Matches(const uint8_t (&opened)[32], uint64_t bytes) const
    {
        return size && size == bytes && BrookUpdateEqual(sha, opened, sizeof(sha));
    }
};

struct DellReceiverLease {
    enum class Phase : uint8_t { Empty, Prepared, Claimed, Challenged, Verifying, Proved, Consumed };
    static constexpr uint64_t LifetimeMs = BROOK_DELL_UPDATE_TRANSFER_MS;

    DellReceiverProcess owner{};
    uint64_t generation = 0, beginMs = 0;
    uint8_t protocol = 0, operation = 0, operatorId[32]{}, bootId[16]{}, transactionId[16]{};
    Phase phase = Phase::Empty;
    uint8_t manifestSha[32]{};

    static bool Present(const uint8_t* bytes, size_t count)
    {
        for (size_t i = 0; i < count; ++i) if (bytes[i]) return true;
        return false;
    }

    bool Prepare(const DellReceiverTarget& target, const DellReceiverProcess& process,
                 bool measured, uint8_t suite, bool recovery, uint64_t current, uint64_t now,
                 const uint8_t (&operatorKeyId)[32], const uint8_t (&boot)[16],
                 const uint8_t (&transaction)[16])
    {
        if (phase != Phase::Empty || !target.path || !measured || recovery ||
            !current || current == ~uint64_t{0} || suite != BrookBridgeV3OperatorSuite ||
            !process.initialRoot || !process.incarnation || !process.job || !process.pid ||
            process.pid != process.leader || !Present(operatorKeyId, sizeof(operatorKeyId)) ||
            !Present(boot, sizeof(boot)) || !Present(transaction, sizeof(transaction)))
            return false;
        owner = process;
        generation = current;
        beginMs = now;
        protocol = target.protocol;
        operation = target.operation;
        __builtin_memcpy(operatorId, operatorKeyId, sizeof(operatorId));
        __builtin_memcpy(bootId, boot, sizeof(bootId));
        __builtin_memcpy(transactionId, transaction, sizeof(transactionId));
        phase = Phase::Prepared;
        return true;
    }

    bool Owns(const DellReceiverProcess& caller) const
    {
        return phase != Phase::Empty && owner.incarnation == caller.incarnation && owner.pid == caller.pid;
    }

    bool Current(const DellReceiverProcess& caller, uint64_t current, uint64_t now,
                 uint8_t suite, bool recovery) const
    {
        return Owns(caller) && caller.initialRoot && caller.pid == caller.leader &&
               caller.job == owner.job && !recovery && suite == BrookBridgeV3OperatorSuite &&
               current == generation && current != ~uint64_t{0} && now - beginMs < LifetimeMs;
    }

    bool Claim(uint8_t requested)
    {
        if (phase != Phase::Prepared || requested != protocol) return false;
        phase = Phase::Claimed;
        return true;
    }

    bool MatchesHello(const BrookBridgeV3ClientHello& hello) const
    {
        return phase == Phase::Claimed && hello.protocol == protocol && hello.operation == operation &&
               BrookUpdateEqual(hello.operator_id, operatorId, sizeof(operatorId)) &&
               BrookUpdateEqual(hello.boot_id, bootId, sizeof(bootId)) &&
               BrookUpdateEqual(hello.transaction_id, transactionId, sizeof(transactionId));
    }

    bool RecordChallenge(const BrookBridgeV3ClientHello& hello)
    {
        if (!MatchesHello(hello)) return false;
        phase = Phase::Challenged;
        return true;
    }

    bool BeginProof()
    {
        if (phase != Phase::Challenged) return false;
        phase = Phase::Verifying;
        return true;
    }

    bool CompleteProof(bool verified)
    {
        if (phase != Phase::Verifying) return false;
        phase = verified ? Phase::Proved : Phase::Claimed;
        return verified;
    }

    bool ProvedUpdate() const
    {
        return phase == Phase::Proved && protocol == BrookBridgeV3Update;
    }

    bool RecordManifest(const uint8_t (&sha)[32])
    {
        if (!ProvedUpdate() || !Present(sha, sizeof(sha))) return false;
        if (Present(manifestSha, sizeof(manifestSha))) return MatchesManifest(sha);
        __builtin_memcpy(manifestSha, sha, sizeof(manifestSha));
        return true;
    }

    bool MatchesManifest(const uint8_t (&sha)[32]) const
    {
        return HoldsUpdate() && BrookUpdateEqual(manifestSha, sha, sizeof(sha));
    }

    bool HoldsUpdate() const
    {
        return ProvedUpdate() && Present(manifestSha, sizeof(manifestSha));
    }

    bool ConsumeUpdate()
    {
        if (!HoldsUpdate()) return false;
        phase = Phase::Consumed;
        return true;
    }
};

} // namespace brook
