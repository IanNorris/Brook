#include "debug_bridge_v3.h"
#include "net.h"
#include "update/bridge_v3.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "rtx_pairing_worker_lease.h"
#include "update/debug_pairing_state.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
std::string incoming, outgoing;
char bootEpoch[33]{};
char console[512]{};
uint64_t now=1;
bool idle=false, hasEntropy=true;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
bool pairingBacking=true, revokeBeforeDispatch=false, revokeInDispatch=false;
uint64_t retireBeforeDispatch=0, checkedVolume=7;
unsigned pairedDispatches=0, dispatchSuite=0, connectedNotices=0;
bool disconnectInNotice=false;
uint8_t noticeOperator[32]{};
bool lastRoleReadOnly=false;
#endif

std::string Hello(bool known, uint8_t protocol=BrookBridgeV3Command)
{
    constexpr std::array<uint8_t,32> key{
        0x03,0xa1,0x07,0xbf,0xf3,0xce,0x10,0xbe,0x1d,0x70,0xdd,0x18,0xe7,0x4b,0xc0,0x99,
        0x67,0xe4,0xd6,0x30,0x9b,0xa5,0x0d,0x5f,0x1d,0xdc,0x86,0x64,0x12,0x55,0x31,0xb8,
    };
    BrookBridgeV3ClientHello hello{};
    hello.protocol=protocol;
    hello.operation=1;
    hello.boot_id[0]=1;
    hello.transaction_id[0]=1;
    hello.nonce[0]=1;
    hello.ephemeral[0]=1;
    if(known)BrookBridgeV3OperatorId(hello.operator_id,key.data());
    else hello.operator_id[0]=1;
    uint8_t wire[BrookBridgeV3ClientBytes];
    BrookBridgeV3EncodeClient(wire,&hello);
    return {reinterpret_cast<const char*>(wire),sizeof(wire)};
}

std::string Serve(std::string wire,bool local=false,bool readOnly=false)
{
    incoming=wire;
    outgoing.clear();
    brook::DebugBridgeV3Serve(1,2,local,now+5,readOnly);
    return outgoing;
}
}

bool RdrandU64(uint64_t* out)
{
    if(!hasEntropy)return false;
    *out=0x0101010101010101;
    return true;
}

namespace brook {
uint64_t ApicTickCount(){return now;}
extern "C" void SchedulerSleepMs(uint32_t ms){now+=ms;}
int SockRecv(int,void* out,uint32_t len,bool)
{
    if(incoming.empty())return idle?-11:0;
    const auto count=std::min<size_t>(len,incoming.size());
    std::memcpy(out,incoming.data(),count);
    incoming.erase(0,count);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if (incoming.empty() && revokeBeforeDispatch) DebugBridgeV3RevokeLocalPairing();
    if (incoming.empty() && retireBeforeDispatch) g_rtxPairingWorkerLease.Retire(retireBeforeDispatch);
#endif
    return static_cast<int>(count);
}
int SockSendBefore(int,const void* source,uint32_t len,uint64_t)
{
    outgoing.append(static_cast<const char*>(source),len);
    return static_cast<int>(len);
}
int SockSendUntil(int sock,const void* source,uint32_t len,uint64_t deadline)
{
    return SockSendBefore(sock,source,len,deadline);
}
bool DebugEpochInitialize(const char* proposal){std::memcpy(bootEpoch,proposal,sizeof(bootEpoch));return true;}
bool DebugEpochMatches(const char* expected){return std::strcmp(bootEpoch,expected)==0;}
#if defined(BROOK_RTX_PAIRING_RUNTIME)
bool UsbSystemPairingBackingAvailable(){return pairingBacking;}
uint64_t UsbSystemPairingCheckedVolume(){return pairingBacking?checkedVolume:0;}
void RtxPairingReportConnection(uint64_t generation,const uint8_t (&key)[32])
{
    ++connectedNotices;
    std::memcpy(noticeOperator,key,sizeof(key));
    BrookDebugPairingUiStatus view{};
    assert(DebugBridgeV3ReadPairedStatus(view) && generation==view.generation &&
           (view.flags&BROOK_DEBUG_PAIRING_CONNECTED));
    if(disconnectInNotice) {
        assert(!DebugBridgeV3DisconnectPaired(generation-1));
        assert(DebugBridgeV3DisconnectPaired(generation));
        assert(DebugBridgeV3ReadPairedStatus(view) && !(view.flags&BROOK_DEBUG_PAIRING_CONNECTED));
    }
}
void RtxPairingReportDisconnection(){}
bool DebugChannelSetReplyWriter(DebugReplyWriter,void*,bool encrypted,bool readOnly)
{
    assert(encrypted);
    lastRoleReadOnly=readOnly;
    return true;
}
void DebugChannelClearReplyWriter(){}
void DebugPresenceRequestBegin(uint32_t){}
void DebugPresenceRequestEnd(){}
void DebugHandleCommand(const char*,uint32_t)
{
    ++pairedDispatches;
    dispatchSuite=DebugBridgeV3ReplySuite();
    assert(!DebugBridgeV3LocalCommandsDrained());
    if (revokeInDispatch) {
        DebugBridgeV3RevokeLocalPairing();
        assert(!DebugBridgeV3LocalCommandsDrained());
    }
}
#else
bool DebugChannelSetReplyWriter(DebugReplyWriter,void*,bool,bool){assert(false);return false;}
void DebugChannelClearReplyWriter(){assert(false);}
void DebugPresenceRequestBegin(uint32_t){assert(false);}
void DebugPresenceRequestEnd(){assert(false);}
void DebugHandleCommand(const char*,uint32_t){assert(false);}
#endif
const char* BuildGitHash(){return "review-test";}
extern "C" void KPrintf(const char* format,...)
{
    va_list args;
    va_start(args,format);
    const size_t used=std::strlen(console);
    std::vsnprintf(console+used,sizeof(console)-used,format,args);
    va_end(args);
}
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
namespace {
using namespace brook;
using debug_pairing::StoreState;

std::string PairedRequest(const StoreState& state,const uint8_t (&operatorSecret)[64],
                          const char* command,bool wrongBoot=false,uint8_t operation=1,bool zeroBoot=false)
{
    uint8_t clientPrivate[32]{},serverPrivate[32]{};
    std::memset(clientPrivate,69,sizeof(clientPrivate));
    std::memset(serverPrivate,1,sizeof(serverPrivate));
    BrookBridgeV3ClientHello hello{};
    hello.protocol=BrookBridgeV3Command;
    hello.operation=operation;
    // A status probe with no boot claim (MC's first attach) carries a zero boot.
    std::memset(hello.boot_id,zeroBoot?0:wrongBoot?2:1,sizeof(hello.boot_id));
    hello.transaction_id[0]=1;
    hello.nonce[0]=2;
    BrookBridgeV3OperatorId(hello.operator_id,state.operatorKey[0]);
    crypto_x25519_public_key(hello.ephemeral,clientPrivate);
    uint8_t client[BrookBridgeV3ClientBytes];
    BrookBridgeV3EncodePairedClient(client,&hello);
    BrookBridgeV3ServerHello challenge{};
    std::memset(challenge.boot_id,1,sizeof(challenge.boot_id));
    std::memset(challenge.nonce,1,sizeof(challenge.nonce));
    crypto_x25519_public_key(challenge.ephemeral,serverPrivate);
    uint8_t server[BrookBridgeV3DeviceServerBytes],proof[BrookBridgeV3ProofBytes];
    assert(BrookBridgeV3ProveDevice(server,&challenge,client,state.deviceSeed));
    BrookBridgeV3SignPaired(proof,operatorSecret,client,server);
    BrookBridgeV3Stream request{},reply{};
    assert(BrookBridgeV3StartPaired(&request,&reply,clientPrivate,challenge.ephemeral,client,server,proof));
    std::string wire(reinterpret_cast<const char*>(client),sizeof(client));
    wire.append(reinterpret_cast<const char*>(proof),sizeof(proof));
    uint8_t header[BrookBridgeV3HeaderBytes],body[256]{},tag[BrookBridgeV3TagBytes];
    const unsigned length=std::strlen(command);
    assert(length<=sizeof(body));
    const auto add=[&](uint8_t type,const char* plain,unsigned bytes) {
        assert(BrookBridgeV3Seal(&request,header,body,tag,type,
                                reinterpret_cast<const uint8_t*>(plain),bytes));
        wire.append(reinterpret_cast<const char*>(header),sizeof(header));
        wire.append(reinterpret_cast<const char*>(body),bytes);
        wire.append(reinterpret_cast<const char*>(tag),sizeof(tag));
    };
    add(BrookBridgeV3Data,command,length);
    add(BrookBridgeV3End,nullptr,0);
    return wire;
}

void VerifyPairedCommandRoles()
{
    StoreState state{};
    state.enabled=true;
    state.count=1;
    std::memset(state.deviceSeed,93,sizeof(state.deviceSeed));
    uint8_t seed[32]{},secret[64]{};
    std::memset(seed,67,sizeof(seed));
    crypto_ed25519_key_pair(secret,state.operatorKey[0],seed);
    const auto rw=PairedRequest(state,secret,"@123 bridge hardware reset\n");
    const auto ro=PairedRequest(state,secret,"@123 bridge status\n");
    assert(Serve(rw).empty() && pairedDispatches==0);
    assert(!DebugBridgeV3PairedPolicyActive());

    DebugBridgeV3PairedOwner owner{};
    pairingBacking=false;
    assert(!DebugBridgeV3ReadPairedOwner(owner));
    pairingBacking=true;
    assert(DebugBridgeV3ReadPairedOwner(owner) && owner.volume==7 && owner.boot[0]==1);
    StoreState invalid=state;
    std::memset(invalid.operatorKey[0],0,32);
    invalid.operatorKey[0][0]=1; // compressed identity, invalid as an operator
    assert(!DebugBridgeV3PublishPairedPolicy(invalid,owner));
    StoreState empty{};
    assert(!DebugBridgeV3PublishPairedPolicy(empty,owner)); // Off is a revoke, never a policy
    auto wrongBoot=owner;
    wrongBoot.boot[0]^=1;
    assert(!DebugBridgeV3PublishPairedPolicy(state,wrongBoot));
    auto wrongVolume=owner;
    ++wrongVolume.volume;
    assert(!DebugBridgeV3PublishPairedPolicy(state,wrongVolume));
    pairingBacking=false;
    assert(!DebugBridgeV3PublishPairedPolicy(state,owner));
    pairingBacking=true;
    assert(DebugBridgeV3PublishPairedPolicy(state,owner,true) && DebugBridgeV3PairedPolicyActive());
    BrookDebugPairingUiStatus view{};
    assert(DebugBridgeV3ReadPairedStatus(view) && view.flags==BROOK_DEBUG_PAIRING_PERSISTENT);
    assert(view.operator_count==1 && std::strlen(view.fingerprint[0])==64);
    assert(!DebugBridgeV3DisconnectPaired(view.generation)); // idle pairing stays enrolled
    disconnectInNotice=true;
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==0);
    assert(connectedNotices==1 && !std::memcmp(noticeOperator,state.operatorKey[0],32));
    assert(DebugBridgeV3ReadPairedStatus(view) && view.flags==BROOK_DEBUG_PAIRING_PERSISTENT);
    disconnectInNotice=false;
    assert(!DebugBridgeV3PublishPairedPolicy(state,owner)); // replacement needs a revoke first
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==1 && !lastRoleReadOnly);
    assert(Serve(ro,false,true).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==2 && lastRoleReadOnly);
    assert(Serve(rw,false,true).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==2 && lastRoleReadOnly);
    // A stale boot pin learns the new boot from the signed challenge only.
    const auto notified=connectedNotices;
    assert(Serve(PairedRequest(state,secret,"@123 bridge status\n",true)).size()==BrookBridgeV3DeviceServerBytes);
    assert(pairedDispatches==2 && connectedNotices==notified);
    // MC's unbound status probe (operation 0, zero boot) also only learns the
    // boot: suite 2 needs the exact boot even for status, unlike suite 1. The
    // client must retry with the boot from the verified challenge.
    assert(Serve(PairedRequest(state,secret,"@123 bridge hardware caps\n",false,0,true)).size()==
           BrookBridgeV3DeviceServerBytes);
    assert(pairedDispatches==2);
    // The same status probe with the learned boot dispatches, and the reply
    // writer reports suite 2 to `bridge hardware caps` for that session only.
    assert(DebugBridgeV3ReplySuite()==BrookBridgeV3OperatorSuite);
    assert(Serve(PairedRequest(state,secret,"@123 bridge hardware caps\n",false,0)).size()>
           BrookBridgeV3DeviceServerBytes && pairedDispatches==3);
    assert(dispatchSuite==BrookBridgeV3DeviceIdentitySuite);
    assert(DebugBridgeV3ReplySuite()==BrookBridgeV3OperatorSuite);

    // The onboarding worker's lease is irrelevant to the boot-scoped owner.
    assert(g_rtxPairingWorkerLease.Arm(21));
    g_rtxPairingWorkerLease.Retire(21);
    assert(!g_rtxPairingWorkerLease.Owner());
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==4);

    // Loss or replacement of the checked volume ends this policy.
    pairingBacking=false;
    assert(Serve(rw).empty() && pairedDispatches==4);
    pairingBacking=true;
    ++checkedVolume;
    assert(Serve(rw).empty() && pairedDispatches==4);
    --checkedVolume;
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==5);

    revokeBeforeDispatch=true;
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==5);
    revokeBeforeDispatch=false;
    assert(!DebugBridgeV3PairedPolicyActive() && Serve(rw).empty());
    // An owner captured before the revoke cannot republish.
    assert(!DebugBridgeV3PublishPairedPolicy(state,owner));
    assert(DebugBridgeV3ReadPairedOwner(owner) && DebugBridgeV3PublishPairedPolicy(state,owner));
    revokeInDispatch=true;
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==6);
    revokeInDispatch=false;
    assert(DebugBridgeV3LocalCommandsDrained() && Serve(rw).empty());
    assert(DebugBridgeV3ReadPairedOwner(owner) && DebugBridgeV3PublishPairedPolicy(state,owner));
    assert(Serve(rw).size()>BrookBridgeV3DeviceServerBytes && pairedDispatches==7);
    DebugBridgeV3RevokeLocalPairing();
    assert(Serve(rw).empty() && brook::DebugBridgeV3Available()); // legacy policy is independent
}
} // namespace
#endif

int main()
{
    hasEntropy=false;
    brook::DebugBridgeV3Initialize();
    brook::DebugBridgeV3LogBoot();
    assert(std::strstr(console,"operators=1 ready=0\n"));
    assert(std::strstr(console,"initrd_sha256=unavailable\n"));
    assert(Serve(Hello(true))=="BRKREFU3");
    assert(Serve(Hello(true,BrookBridgeV3Bulk)).empty());
    hasEntropy=true;
    brook::DebugBridgeV3Initialize();
    const uint8_t bootImage[]={'t','e','s','t'};
    brook::DebugBridgeV3MeasureInitrd(bootImage,sizeof(bootImage));
    console[0]=0;
    brook::DebugBridgeV3LogBoot();
    const std::string expected=
        "BRIDGE_V3_LOCAL build=review-test boot_id=01010101010101010101010101010101 operators=1 ready=1\n"
        "BRIDGE_V3_LOCAL policy_sha256="+std::string(brook::DebugBridgeV3PolicySha256())+
        "\nBRIDGE_V3_LOCAL initrd_sha256=9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08\n";
    assert(console==expected);
    assert(Serve(Hello(false))=="BRKREFU3");
    auto invalid=Hello(false);
    invalid[9]=BrookBridgeV3DeviceIdentitySuite;
    assert(Serve(invalid).empty());
    assert(Serve(Hello(true),true).empty());

    hasEntropy=false;
    assert(Serve(Hello(true))=="BRKREFU3");
    hasEntropy=true;
    // Use the current boot pin so this malformed proof is read and rejected
    // after the challenge, without a refusal marker or authenticated READY.
    auto proof=Hello(true);
    std::fill_n(proof.begin()+16,16,'\x01');
    proof.append(BrookBridgeV3ProofBytes,'\0');
    const auto challenge=Serve(proof);
    assert(challenge.size()==BrookBridgeV3ServerBytes && challenge.compare(0,7,"BRKSRV3")==0);

#if defined(BROOK_RTX_PAIRING_RUNTIME)
    VerifyPairedCommandRoles();
#endif
    idle=true;
    const uint64_t started=now;
    assert(Serve("BRK").empty());
    assert(now>=started+5 && now<=started+6);
}
