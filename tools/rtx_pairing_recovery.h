#pragma once

#include "debug_pairing_store.h"

namespace brook::debug_pairing {

enum class RtxRecoveryPhase : uint8_t { Pending=1, Confirmed=2, Revoked=3 };
enum class RtxRecoveryState : uint8_t { Missing, Dormant, Revoked, Invalid, Persistent };
enum class RtxPairingRetention : uint8_t { Legacy=0, Session=1, Persistent=2 };
enum class RtxRecoveryAction : uint8_t { Confirm=1, Revoke=2 };
enum class RtxRecoveryResult : uint8_t { Refused, ConfirmedDormant, Revoked, Uncertain, Committed };

// Exact reviewed metadata. This has no seed, origin, passphrase or policy
// authority. Confirmation covers the displayed device and entire operator set.
struct RtxPendingIdentity {
    uint64_t generation=0;
    uint8_t count=0;
    RtxPairingRetention retention=RtxPairingRetention::Legacy;
    uint8_t device[32]{}, operators[StoreOperators][32]{}, digest[32]{};
    bool Valid() const;
    bool operator==(const RtxPendingIdentity& other) const;
};

// Current boot-scoped checked-volume/service witness. These identities do not
// qualify an automatic restore across reboot.
struct RtxRecoveryScope {
    uint8_t boot[16]{};
    uint64_t checkedVolume=0, service=0;
    bool Valid() const;
    bool operator==(const RtxRecoveryScope& other) const;
};

struct RtxRecoveryReceipt {
    uint64_t prompt=0, sequence=0;
    RtxRecoveryAction action{};
    bool localDevice=false, localSeat=false;
};

struct RtxRecoveryBacking {
    void* context=nullptr;
    PolicyRead (*read)(void*,RtxRecoveryImage&)=nullptr;
    int (*replace)(void*,const RtxRecoveryImage&)=nullptr;
    RtxRecoveryScope (*current)(void*)=nullptr;
    uint64_t (*clock)(void*)=nullptr;
};

// Native controller contract only. Shown requires acknowledgement of the
// exact visible fingerprint prompt. Apply is serialized with the one trusted
// directory writer and consumes its matching, fresh local action once.
class RtxRecoveryConsent {
public:
    uint64_t Shown(RtxRecoveryAction action,const RtxRecoveryScope& scope,
                   const RtxPendingIdentity& identity,uint64_t visibleSequence,uint64_t now);
    RtxRecoveryResult Apply(const RtxRecoveryReceipt& receipt,const RtxPendingIdentity& identity,
                            const RtxRecoveryBacking& backing);
    void Cancel() { prompt_=0; }

private:
    RtxRecoveryScope scope_{};
    RtxPendingIdentity identity_{};
    RtxRecoveryAction action_{};
    uint64_t next_=0,prompt_=0,cutoff_=0,shown_=0,expires_=0;
    bool uncertain_=false;
};

RtxRecoveryState InspectRtxRecovery(PolicyRead read,const RtxRecoveryImage& image,RtxPendingIdentity& identity);
RtxRecoveryState ReadRtxRecovery(int directory,RtxPendingIdentity& identity,uid_t owner=0,gid_t group=0);
// Requires the exact checked directory and the one admitted enrollment writer.
int WriteRtxPending(int directory,const StoreState& state,uid_t owner=0,gid_t group=0,
                    RtxPairingRetention retention=RtxPairingRetention::Legacy);
// Read an exact, committed persistent record without rewriting it.
bool ReadRtxPersistent(int directory,const RtxPendingIdentity& expected,StoreState& state,
                       uid_t owner=0,gid_t group=0);

// Worker side of a kernel-delivered local decision. The kernel writes
// RESTORE only after a physical Confirm of the exact identity the worker
// reported, so the worker re-reads and requires that identity (including
// the image digest) before it writes Confirmed and returns the record for
// the kernel to publish. Confirmed is still dormant across the next reboot.
RtxRecoveryResult ConfirmRtxRecovery(int directory,const RtxPendingIdentity& expected,StoreState& record,
                                     uid_t owner=0,gid_t group=0);
// Disable: replace any present record, valid or not, with a Revoked
// tombstone. A missing record stays missing. Returns 0 or -errno.
int RevokeRtxRecovery(int directory,uid_t owner=0,gid_t group=0);

} // namespace brook::debug_pairing
