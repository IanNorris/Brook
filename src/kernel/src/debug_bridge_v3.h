#pragma once

#include <stdint.h>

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
uint32_t DebugBridgeV3AppendBootIdentity(uint8_t* out, uint32_t capacity);
#else
void DebugBridgeV3Initialize();
#endif
void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length);
#if defined(BROOK_GENERIC_INSTALL)
// Immutable, raw initrd evidence measured before the writable ramdisk mounts.
bool DebugBridgeV3MeasuredInitrd(uint8_t (&sha)[32], uint64_t& bytes);
#endif
void DebugBridgeV3LogBoot();
void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline);

unsigned DebugBridgeV3OperatorKeyCount();
unsigned DebugBridgeV3ActiveSuite();
bool DebugBridgeV3Available();
const char* DebugBridgeV3PolicySha256();
const char* DebugBridgeV3InitrdSha256();

}
