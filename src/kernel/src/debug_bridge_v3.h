#pragma once

#include <stdint.h>
#include "../../shared/brook_debug_pairing_ui.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "debug_paired_helper_policy.h"
#endif

namespace brook {

void DebugBridgeV3Initialize();
void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length);
void DebugBridgeV3LogBoot();
void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline, bool readOnly=false);

unsigned DebugBridgeV3OperatorKeyCount();
// Handshake suite of the v3 session that owns the current reply writer
// (1 operator allowlist, 2 paired device identity); 1 outside a session.
unsigned DebugBridgeV3ReplySuite();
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
