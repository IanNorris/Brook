#pragma once

#include <stdint.h>

namespace brook {

#if defined(BROOK_GENERIC_INSTALL)
struct BootInstallPolicy;
struct BootInstallRecoveryLog;
void DebugBridgeV3Initialize(const BootInstallPolicy* policy);
void DebugBridgeV3InitializeRecovery(const BootInstallRecoveryLog* policy);
// Normal-boot identity for local pairing. It does not imply bridge admission.
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16]);
#else
void DebugBridgeV3Initialize();
#endif
void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length);
void DebugBridgeV3LogBoot();
void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline);

unsigned DebugBridgeV3OperatorKeyCount();
bool DebugBridgeV3Available();
const char* DebugBridgeV3PolicySha256();
const char* DebugBridgeV3InitrdSha256();

}
