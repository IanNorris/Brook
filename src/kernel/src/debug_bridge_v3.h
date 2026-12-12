#pragma once

#include <stdint.h>
#include "../../shared/brook_debug_pairing_ui.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "debug_paired_helper_policy.h"
#endif

namespace brook {

#if defined(BROOK_GENERIC_INSTALL)
struct BootInstallPolicy;
struct BootInstallRecoveryLog;
namespace debug_pairing { struct StoreState; }
// Internal controller entry points. No syscall or remote input reaches these
// without ownership checks from the local pairing worker adapter.
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
struct Process;
struct FdEntry;
enum class DellReceiverOperation : uint8_t;
struct DellReceiverCommandAdmission;
void DebugBridgeV3CaptureDellReceivers();
// Private seam for an authenticated, boot-bound v3 command. The caller
// copies its admission from the same command, owns the job tag and fds,
// and must schedule the result or revoke its record before discarding it.
Process* DebugBridgeV3PrepareDellReceiver(DellReceiverOperation, const DellReceiverCommandAdmission&,
    const uint8_t (&transaction)[16], const uint8_t (&bulkId)[16], const FdEntry* fds, uint64_t jobTag);
bool DebugBridgeV3HoldsUpdateLease(const Process&);
bool DebugBridgeV3ConsumeDellUpdateLease(const Process&);
void DebugBridgeV3DellReceiverReexec(const Process&);
void DebugBridgeV3PairedReceiverExiting(const Process* child);
int64_t sys_brook_debug_pairing_receiver(uint64_t operation, uint64_t value, uint64_t user,
                                         uint64_t size, uint64_t, uint64_t);
bool DebugBridgeV3HasMeasuredLegacyPairingPolicy();
bool DebugBridgeV3ResumeMeasuredLegacyPairingPolicy();
#endif
void DebugBridgeV3RevokeLocalPairing();
bool DebugBridgeV3LocalCommandsDrained();
bool DebugBridgeV3PublishLocalPairing(const debug_pairing::StoreState& state);
void DebugBridgeV3Initialize(const BootInstallPolicy* policy);
void DebugBridgeV3InitializeRecovery(const BootInstallRecoveryLog* policy);
// Normal-boot identity for local pairing. It does not imply bridge admission.
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16]);
#else
void DebugBridgeV3Initialize();
#endif
void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length);
// Panic-QR boot identity record (bridge boot id + verified kernel SHA-256),
// once the bridge is ready on a loader-verified kernel; else 0 bytes. Both
// bridge builds publish it.
uint32_t DebugBridgeV3AppendBootIdentity(uint8_t* out, uint32_t capacity);
// The boot_status reason the bridge endpoint is not listening, or nullptr
// when it is (and on bridge-less kernels, whose legacy listener is).
const char* DebugBridgeV3StatusRefusal();
#if defined(BROOK_GENERIC_INSTALL)
// Immutable, raw initrd evidence measured before the writable ramdisk mounts.
bool DebugBridgeV3MeasuredInitrd(uint8_t (&sha)[32], uint64_t& bytes);
#endif
void DebugBridgeV3LogBoot();
void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline, bool readOnly=false);

unsigned DebugBridgeV3OperatorKeyCount();
// Handshake suite of the v3 session that owns the current reply writer
// (1 operator allowlist, 2 paired device identity); 1 outside a session.
// Generic (Dell) kernels report the active policy suite instead.
unsigned DebugBridgeV3ReplySuite();
#if defined(BROOK_GENERIC_INSTALL)
unsigned DebugBridgeV3ActiveSuite();
#endif
bool DebugBridgeV3Available();
const char* DebugBridgeV3PolicySha256();
const char* DebugBridgeV3InitrdSha256();

#if defined(BROOK_RTX_PAIRING_RUNTIME)
namespace debug_pairing { struct StoreState; }

struct ExecutableImage;
void DebugBridgeV3PinPairedHelpers();
bool DebugBridgeV3PairedHelperImage();
bool DebugBridgeV3PairedHelpersReady();
bool DebugBridgeV3HelperCoexistenceImage();
PairedHelperImage DebugBridgeV3CheckPairedHelperImage(const char* resolved,const ExecutableImage&);
bool DebugBridgeV3CopyJobGrant(DebugPairedGrant& out,bool& staticHelper);
void DebugBridgeV3HelperDrained();
int64_t DebugBridgeV3PairedHelper(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);

bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16]);

// Paired Command authority is boot-scoped: it belongs to this boot ID and the
// exact checked-volume publication, not to the onboarding worker. The
// revocation epoch is captured when a publication is authorized (durable
// enrollment or local restore Confirm); any revoke in between voids it.
struct DebugBridgeV3PairedOwner {
    uint8_t boot[16]{};
    uint64_t volume=0, revocations=0;
};
bool DebugBridgeV3ReadPairedOwner(DebugBridgeV3PairedOwner& out);
// Installs a nonempty enabled policy only when no paired policy is present,
// no paired command is in flight and the owner is still exact.
bool DebugBridgeV3PublishPairedPolicy(const debug_pairing::StoreState&, const DebugBridgeV3PairedOwner&,
                                      bool persistent=false);
bool DebugBridgeV3ReadPairedStatus(BrookDebugPairingUiStatus& out);
#if !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
// Desktop hooks receive only authenticated public identity and generation.
void RtxPairingReportConnection(uint64_t generation,const uint8_t (&operatorKey)[32]);
void RtxPairingReportDisconnection();
#endif
// Fence current authenticated sessions while keeping the enrolled policy.
bool DebugBridgeV3DisconnectPaired(uint64_t expectedGeneration);
void DebugBridgeV3RevokeLocalPairing();
bool DebugBridgeV3LocalCommandsDrained();
bool DebugBridgeV3PairedPolicyActive();
#endif

}
