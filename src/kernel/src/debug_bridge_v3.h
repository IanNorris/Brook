#pragma once

#include <stdint.h>

namespace brook {

void DebugBridgeV3Initialize();
void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length);
void DebugBridgeV3LogBoot();
void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline, bool readOnly=false);

unsigned DebugBridgeV3OperatorKeyCount();
bool DebugBridgeV3Available();
const char* DebugBridgeV3PolicySha256();
const char* DebugBridgeV3InitrdSha256();

#if defined(BROOK_RTX_PAIRING_RUNTIME)
namespace debug_pairing { struct StoreState; }
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16]);
bool DebugBridgeV3PublishLocalPairing(const debug_pairing::StoreState&, uint64_t workerIncarnation);
void DebugBridgeV3RevokeLocalPairing();
bool DebugBridgeV3LocalCommandsDrained();
#endif

}
