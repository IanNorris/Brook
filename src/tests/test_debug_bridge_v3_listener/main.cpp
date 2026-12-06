#include "debug_bridge_v3.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "boot_protocol/boot_install_policy.h"
#include "panic_boot_identity.h"
#include "debug_overlay.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "update/debug_pairing_state.h"
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
#include "brook_debug_pairing_receiver.h"
#include "process.h"
#endif
#endif
#include "net.h"
#include "update/bridge_v3.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace {
std::string incoming, outgoing;
char bootEpoch[33]{};
char console[512]{};
uint64_t now=1;
bool idle=false, hasEntropy=true;
constexpr std::array<uint8_t,32> OperatorKey{
    0x03,0xa1,0x07,0xbf,0xf3,0xce,0x10,0xbe,0x1d,0x70,0xdd,0x18,0xe7,0x4b,0xc0,0x99,
    0x67,0xe4,0xd6,0x30,0x9b,0xa5,0x0d,0x5f,0x1d,0xdc,0x86,0x64,0x12,0x55,0x31,0xb8,
};
#if defined(BROOK_GENERIC_INSTALL)
unsigned starts = 0, reads = 0;
bool allowEpoch = true, revokeBeforeCommand = false, verifiedBootElf = false;
unsigned pairedDispatches = 0;
unsigned snapshots = 0;
brook::DebugReplyWriter writer = nullptr;
void* writerContext = nullptr;
#endif

std::string Hello(bool known, uint8_t protocol=BrookBridgeV3Command)
{
    BrookBridgeV3ClientHello hello{};
    hello.protocol=protocol;
    hello.operation=1;
    hello.boot_id[0]=1;
    hello.transaction_id[0]=1;
    hello.nonce[0]=1;
    hello.ephemeral[0]=1;
    if(known)BrookBridgeV3OperatorId(hello.operator_id,OperatorKey.data());
    else hello.operator_id[0]=1;
    uint8_t wire[BrookBridgeV3ClientBytes];
    BrookBridgeV3EncodeClient(wire,&hello);
    return {reinterpret_cast<const char*>(wire),sizeof(wire)};
}

std::string Serve(std::string wire,bool local=false)
{
    incoming=wire;
    outgoing.clear();
    brook::DebugBridgeV3Serve(1,2,local,now+5);
    return outgoing;
}
}

bool RdrandU64(uint64_t* out)
{
    if(!hasEntropy)return false;
    *out=0x0101010101010101;
    return true;
}

#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
namespace {
brook::Process helper{};
brook::Process* currentHelper = nullptr;
}
#endif

namespace brook {
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
Process* ProcessCurrent() { return currentHelper; }
uint64_t CopyFromUserBytes(void* out, uint64_t in, uint64_t n)
{
    if (!in) return 0;
    std::memcpy(out, reinterpret_cast<const void*>(in), n);
    return n;
}
uint64_t CopyToUserBytes(uint64_t out, const void* in, uint64_t n)
{
    if (!out) return 0;
    std::memcpy(reinterpret_cast<void*>(out), in, n);
    return n;
}
#endif
uint64_t ApicTickCount(){return now;}
extern "C" void SchedulerSleepMs(uint32_t ms){now+=ms;}
int SockRecv(int,void* out,uint32_t len,bool)
{
#if defined(BROOK_GENERIC_INSTALL)
    ++reads;
    if (revokeBeforeCommand && outgoing.size() >=
        BrookBridgeV3DeviceServerBytes + BrookBridgeV3HeaderBytes + BrookBridgeV3TagBytes) {
        revokeBeforeCommand = false;
        DebugBridgeV3RevokeLocalPairing();
    }
#endif
    if(incoming.empty())return idle?-11:0;
    const auto count=std::min<size_t>(len,incoming.size());
    std::memcpy(out,incoming.data(),count);
    incoming.erase(0,count);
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
bool DebugEpochInitialize(const char* proposal)
{
#if defined(BROOK_GENERIC_INSTALL)
    if (!allowEpoch) return false;
#endif
    std::memcpy(bootEpoch,proposal,sizeof(bootEpoch));
    return true;
}
bool DebugEpochMatches(const char* expected){return std::strcmp(bootEpoch,expected)==0;}
#if defined(BROOK_GENERIC_INSTALL)
bool BootTimingHandoffVerifiedKernel(BootVerifiedKernel* out)
{
    if (!verifiedBootElf) return false;
    *out = {};
    out->version = BootVerifiedKernelVersion;
    out->size = sizeof(*out);
    out->sha256[0] = 8;
    return true;
}
bool DebugChannelSetReplyWriter(DebugReplyWriter callback,void* context,bool authenticated)
{
    assert(authenticated && callback && !writer);
    writer = callback;
    writerContext = context;
    return true;
}
void DebugChannelClearReplyWriter() { assert(writer); writer = nullptr; }
void DebugHardwareLogsReply(uint32_t cursor, uint32_t limit, bool nonblocking)
{
    assert(nonblocking && writer && cursor == 7 && limit == 64);
    ++snapshots;
    constexpr char json[] = "{\"logs_api\":1,\"lines\":[\"checker waiting\"]}\n";
    assert(writer(writerContext, json, sizeof(json) - 1) == static_cast<int>(sizeof(json) - 1));
}
#else
bool DebugChannelSetReplyWriter(DebugReplyWriter,void*,bool){assert(false);return false;}
void DebugChannelClearReplyWriter(){assert(false);}
#endif
void DebugPresenceRequestBegin(uint32_t){assert(false);}
void DebugPresenceRequestEnd(){assert(false);}
void DebugHandleCommand(const char* command,uint32_t length)
{
#if defined(BROOK_GENERIC_INSTALL)
    constexpr char expected[] = "@123 bridge hardware caps";
    assert(length == sizeof(expected) - 1 && std::memcmp(command, expected, length) == 0);
    assert(!DebugBridgeV3LocalCommandsDrained());
    ++pairedDispatches;
#else
    (void)command;
    (void)length;
    assert(false);
#endif
}
const char* BuildGitHash(){return "review-test";}
#if defined(BROOK_GENERIC_INSTALL)
void DebugTcpStart() { ++starts; }
#endif
extern "C" void KPrintf(const char* format,...)
{
    va_list args;
    va_start(args,format);
    const size_t used=std::strlen(console);
    std::vsnprintf(console+used,sizeof(console)-used,format,args);
    va_end(args);
}
}

#if defined(BROOK_GENERIC_INSTALL)
int main()
{
    using namespace brook;
    BootInstallPolicy policy{};
    policy.version = BootInstallPolicyVersion;
    policy.size = sizeof(policy);
    policy.scheduler = BootInstallScheduler::Eevdf;
    const auto denied = [](const BootInstallPolicy* candidate) {
        DebugBridgeV3Initialize(candidate);
        assert(!DebugBridgeV3Available());
        const auto before = starts;
        DebugTcpSpawn();
        assert(starts == before);
        const auto beforeRead = reads;
        assert(Serve("bridge hardware caps\n").empty());
        assert(Serve(Hello(true)).empty());
        assert(reads == beforeRead);
    };
    denied(nullptr);
    denied(&policy);
    policy.operatorCount = 1;
    denied(&policy); // declared zero key
    policy.operatorKeys[0][0] = 1;
    assert(BootInstallPolicyValid(policy));
    denied(&policy); // Ed25519 identity point passes framing, never admits a listener
    std::copy(OperatorKey.begin(), OperatorKey.end(), policy.operatorKeys[0]);
    policy.operatorKeys[1][0] = 1;
    denied(&policy); // undeclared trailing key
    policy.operatorCount = 2;
    denied(&policy); // one invalid point disables the whole policy
    policy.operatorCount = 1;
    policy.operatorKeys[1][0] = 0;
    ++policy.version;
    denied(&policy);
    --policy.version;
    hasEntropy = false;
    denied(&policy);
    hasEntropy = true;
    allowEpoch = false;
    denied(&policy);
    allowEpoch = true;
    DebugBridgeV3Initialize(&policy);
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    assert(DebugBridgeV3HasMeasuredLegacyPairingPolicy() && !DebugBridgeV3Available());
    assert(Serve(Hello(true)).empty());
    assert(DebugBridgeV3ResumeMeasuredLegacyPairingPolicy());
#endif
    assert(DebugBridgeV3Available() && DebugBridgeV3OperatorKeyCount() == 1);
    DebugTcpSpawn();
    assert(starts == 1);
    assert(Serve("bridge hardware caps\n").empty());
    assert(Serve("@123 bridge hardware caps\n").empty());
    assert(Serve(Hello(true), true).empty());
    assert(Serve(Hello(false)) == "BRKREFU3");

    uint8_t seed[32], secret[64], publicKey[32];
    for (unsigned i = 0; i < sizeof(seed); ++i) seed[i] = static_cast<uint8_t>(i);
    crypto_ed25519_key_pair(secret, publicKey, seed);
    assert(std::memcmp(publicKey, OperatorKey.data(), OperatorKey.size()) == 0);
    uint8_t clientSecret[32]{9};
    BrookBridgeV3ClientHello hello{};
    const auto prototype = Hello(true);
    assert(BrookBridgeV3DecodeClient(&hello, reinterpret_cast<const uint8_t*>(prototype.data())));
    std::fill_n(hello.boot_id, sizeof(hello.boot_id), uint8_t{1});
    crypto_x25519_public_key(hello.ephemeral, clientSecret);
    uint8_t client[BrookBridgeV3ClientBytes];
    BrookBridgeV3EncodeClient(client, &hello);
    const std::string helloBytes(reinterpret_cast<const char*>(client), sizeof(client));
    const auto challenge = Serve(helloBytes);
    assert(challenge.size() == BrookBridgeV3ServerBytes);
    const auto* serverBytes = reinterpret_cast<const uint8_t*>(challenge.data());
    BrookBridgeV3ServerHello server{};
    assert(BrookBridgeV3DecodeServer(&server, serverBytes));
    uint8_t proof[BrookBridgeV3ProofBytes];
    BrookBridgeV3Sign(proof, secret, client, serverBytes);
    auto authenticated = Serve(helloBytes + std::string(reinterpret_cast<const char*>(proof), sizeof(proof)));
    assert(authenticated.size() == BrookBridgeV3ServerBytes + BrookBridgeV3HeaderBytes + BrookBridgeV3TagBytes);
    BrookBridgeV3Stream incoming{}, outgoing{};
    assert(BrookBridgeV3Start(&outgoing, &incoming, clientSecret, server.ephemeral, client, serverBytes, proof));
    const auto* ready = reinterpret_cast<const uint8_t*>(authenticated.data()) + BrookBridgeV3ServerBytes;
    assert(ready[0] == BrookBridgeV3Ready);
    assert(BrookBridgeV3Open(&incoming, nullptr, ready, nullptr, 0, ready + BrookBridgeV3HeaderBytes));
    denied(nullptr); // no stale allowlist after a declined initialization

    BootInstallRecoveryLog recovery{};
    recovery.version = BootInstallRecoveryLogVersion;
    recovery.size = sizeof(recovery);
    DebugBridgeV3InitializeRecovery(&recovery);
    DebugTcpSpawn();
    assert(!DebugBridgeV3Available() && starts == 1);
    recovery.operatorCount = 1;
    std::copy(OperatorKey.begin(), OperatorKey.end(), recovery.operatorKeys[0]);
    DebugBridgeV3InitializeRecovery(&recovery);
    DebugTcpSpawn();
    assert(DebugBridgeV3Available() && starts == 2);
    assert(Serve("@123 bridge hardware caps\n").empty());

    auto exchange = [&](const std::string& requestLine, uint8_t operation=1) {
        hello.operation = operation;
        if (!operation) std::fill_n(hello.boot_id, sizeof(hello.boot_id), uint8_t{0});
        else std::fill_n(hello.boot_id, sizeof(hello.boot_id), uint8_t{1});
        BrookBridgeV3EncodeClient(client, &hello);
        const std::string currentHello(reinterpret_cast<const char*>(client), sizeof(client));
        const auto currentChallenge = Serve(currentHello);
        assert(currentChallenge.size() == BrookBridgeV3ServerBytes);
        const auto* rawChallenge = reinterpret_cast<const uint8_t*>(currentChallenge.data());
        BrookBridgeV3Sign(proof, secret, client, rawChallenge);
        assert(BrookBridgeV3Start(&outgoing, &incoming, clientSecret, server.ephemeral,
                                  client, rawChallenge, proof));
        std::string wire = currentHello + std::string(reinterpret_cast<const char*>(proof), sizeof(proof));
        auto requestRecord = [&](uint8_t type, std::string_view body) {
            uint8_t header[BrookBridgeV3HeaderBytes], tag[BrookBridgeV3TagBytes];
            std::string ciphertext(body.size(), '\0');
            assert(BrookBridgeV3Seal(&outgoing, header, reinterpret_cast<uint8_t*>(ciphertext.data()),
                                      tag, type, reinterpret_cast<const uint8_t*>(body.data()), body.size()));
            wire.append(reinterpret_cast<const char*>(header), sizeof(header));
            wire += ciphertext;
            wire.append(reinterpret_cast<const char*>(tag), sizeof(tag));
        };
        requestRecord(BrookBridgeV3Data, requestLine);
        requestRecord(BrookBridgeV3End, {});
        const auto result = Serve(wire);
        std::string response;
        bool terminal = false;
        size_t offset = BrookBridgeV3ServerBytes;
        while (offset < result.size()) {
            const auto* record = reinterpret_cast<const uint8_t*>(result.data() + offset);
            uint32_t bytes = 0;
            assert(result.size() - offset >= BrookBridgeV3HeaderBytes + BrookBridgeV3TagBytes);
            assert(BrookBridgeV3RecordSize(&incoming, record, &bytes));
            assert(result.size() - offset >= BrookBridgeV3HeaderBytes + bytes + BrookBridgeV3TagBytes);
            std::string plaintext(bytes, '\0');
            const auto* cipher = record + BrookBridgeV3HeaderBytes;
            assert(BrookBridgeV3Open(&incoming, reinterpret_cast<uint8_t*>(plaintext.data()),
                                     record, cipher, bytes, cipher + bytes));
            if (record[0] == BrookBridgeV3Data) response += plaintext;
            if (record[0] == BrookBridgeV3End) terminal = true;
            offset += BrookBridgeV3HeaderBytes + bytes + BrookBridgeV3TagBytes;
        }
        assert(terminal == !response.empty());
        return response;
    };
    const auto caps = exchange("@123 bridge hardware caps\n", 0);
    assert(caps.find("\"recovery_only\":true") != std::string::npos);
    assert(caps.find("BRIDGE_END 123\n") != std::string::npos);
    const std::string guard = "@123 bridge guard 01010101010101010101010101010101 ";
    assert(exchange(guard + "bridge hardware caps\n") == caps);
    const auto logs = exchange(guard + "bridge hardware logs 7 64\n");
    assert(logs.find("checker waiting") != std::string::npos && snapshots == 1);
    assert(exchange("@123 bridge guard 02020202020202020202020202020202 bridge hardware logs 7 64\n").empty());
    assert(exchange("@123 bridge hardware logs 7 64\n").empty());
    for (const auto* refused : {"bridge hardware logs 7 65", "bridge hardware logs 7 0",
                                "bridge hardware logs 4294967296 64", "bridge hardware logs 7 64 1",
                                "klog clear", "bridge job caps", "bridge hardware power restart",
                                "bridge input key enter", "bridge hardware logs_follow 7 64",
                                "bridge guard 01010101010101010101010101010101 bridge hardware logs 7 64"})
        assert(exchange(guard + refused + "\n").empty());
    assert(snapshots == 1);
    DebugBridgeV3InitializeRecovery(nullptr);
    DebugTcpSpawn();
    assert(!DebugBridgeV3Available() && starts == 2 && Serve(Hello(true)).empty());

    debug_pairing::StoreState established{};
    established.enabled = true;
    established.count = 1;
    for (unsigned i = 0; i < sizeof(established.deviceSeed); ++i)
        established.deviceSeed[i] = static_cast<uint8_t>(32 + i);
    std::copy(OperatorKey.begin(), OperatorKey.end(), established.operatorKey[0]);
    assert(!DebugBridgeV3PublishLocalPairing(established)); // Recovery never admits pairing.
    verifiedBootElf = true;
    DebugBridgeV3Initialize(nullptr);
    assert(!DebugBridgeV3Available());
    uint8_t panic[PanicBootIdentity::RecordBytes]{};
    assert(!DebugBridgeV3AppendBootIdentity(panic, sizeof(panic))); // pre-pair boot identity is not public-ready
    uint8_t normalBoot[16];
    assert(DebugBridgeV3ReadPairingBootId(normalBoot));
    assert(DebugBridgeV3PublishLocalPairing(established));
    assert(DebugBridgeV3ActiveSuite() == BrookBridgeV3DeviceIdentitySuite);
    assert(!*DebugBridgeV3PolicySha256());
    assert(DebugBridgeV3AppendBootIdentity(panic, sizeof(panic)) == sizeof(panic));
    assert(std::memcmp(panic + 12, normalBoot, sizeof(normalBoot)) == 0 && panic[28] == 8);
    assert(Serve(Hello(true)) == "BRKREFU3");

    uint8_t persistedSecret[64], persistedPublic[32], fingerprint[32], copiedSeed[32];
    std::memcpy(copiedSeed, established.deviceSeed, sizeof(copiedSeed));
    crypto_ed25519_key_pair(persistedSecret, persistedPublic, copiedSeed);
    BrookUpdateHash(persistedPublic, sizeof(persistedPublic), fingerprint);

    hello.operation = 0;
    std::memset(hello.boot_id, 0, sizeof(hello.boot_id));
    BrookBridgeV3EncodePairedClient(client, &hello);
    const std::string pairedHello(reinterpret_cast<const char*>(client), sizeof(client));
    const auto answer = Serve(pairedHello);
    assert(answer.size() == BrookBridgeV3DeviceServerBytes);
    const auto* pairedAnswer = reinterpret_cast<const uint8_t*>(answer.data());
    assert(BrookBridgeV3VerifyDevice(&server, client, pairedAnswer, fingerprint));
    assert(std::memcmp(server.boot_id, normalBoot, sizeof(normalBoot)) == 0);
    BrookBridgeV3SignPaired(proof, secret, client, pairedAnswer);
    assert(BrookBridgeV3StartPaired(&outgoing, &incoming, clientSecret, server.ephemeral,
                                    client, pairedAnswer, proof));
    std::string command = pairedHello + std::string(reinterpret_cast<const char*>(proof), sizeof(proof));
    for (unsigned type : {BrookBridgeV3Data, BrookBridgeV3End}) {
        const std::string body = type == BrookBridgeV3Data ? "@123 bridge hardware caps\n" : "";
        std::string encrypted(body.size(), '\0');
        uint8_t header[BrookBridgeV3HeaderBytes], tag[BrookBridgeV3TagBytes];
        assert(BrookBridgeV3Seal(&outgoing, header, reinterpret_cast<uint8_t*>(encrypted.data()), tag,
                                 type, reinterpret_cast<const uint8_t*>(body.data()), body.size()));
        command.append(reinterpret_cast<const char*>(header), sizeof(header));
        command += encrypted;
        command.append(reinterpret_cast<const char*>(tag), sizeof(tag));
    }
    assert(Serve(command).size() > BrookBridgeV3DeviceServerBytes && pairedDispatches == 1);
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    helper.euid = 0;
    helper.pid = helper.tgid = 123;
    helper.incarnation = 7;
    helper.debugJobId = 4;

    auto broker = [](unsigned operation, uint64_t value, void* bytes, size_t size) {
        return sys_brook_debug_pairing_receiver(operation, value, reinterpret_cast<uint64_t>(bytes), size, 0, 0);
    };
    BrookPairedReceiverLease readyLease{};
    assert(broker(BROOK_PAIR_RECEIVER_CLAIM, BrookBridgeV3Update, &readyLease, sizeof(readyLease)) < 0);
    currentHelper = &helper;
    struct Arm { unsigned role; const char* path; };
    const Arm arms[]{{BrookBridgeV3Update, "/nix/boot/HWUPSYS.ELF"},
                     {BrookBridgeV3Bulk, "/nix/boot/HWBULKZ.ELF"},
                     {BrookBridgeV3Store, "/nix/boot/HWSTORE.ELF"}};
    for (const auto& arm : arms) {
        std::strcpy(helper.exePath, arm.path);
        assert(broker(BROOK_PAIR_RECEIVER_CLAIM, BrookBridgeV3Command, &readyLease, sizeof(readyLease)) < 0);
        assert(!broker(BROOK_PAIR_RECEIVER_CLAIM, arm.role, &readyLease, sizeof(readyLease)));
        assert(readyLease.suite == 2 && readyLease.protocol == arm.role && !DebugBridgeV3LocalCommandsDrained());
        assert(!broker(BROOK_PAIR_RECEIVER_CURRENT, readyLease.generation, nullptr, 0));
        assert(broker(BROOK_PAIR_RECEIVER_CURRENT, readyLease.generation + 1, nullptr, 0) < 0);
        BrookPairedReceiverChallenge transcript{};
        std::memcpy(transcript.boot, normalBoot, sizeof(transcript.boot));
        std::memcpy(transcript.ephemeral, server.ephemeral, sizeof(transcript.ephemeral));
        std::memcpy(transcript.nonce, server.nonce, sizeof(transcript.nonce));
        BrookBridgeV3ClientHello receiverHello = hello;
        receiverHello.protocol = arm.role;
        receiverHello.operation = 1;
        std::memcpy(receiverHello.boot_id, normalBoot, sizeof(receiverHello.boot_id));
        BrookBridgeV3EncodePairedClient(transcript.client, &receiverHello);
        assert(!broker(BROOK_PAIR_RECEIVER_CHALLENGE, readyLease.generation, &transcript, sizeof(transcript)));
        assert(BrookBridgeV3VerifyDevice(&server, transcript.client, transcript.server, fingerprint));
        assert(std::memcmp(transcript.operator_key, publicKey, sizeof(publicKey)) == 0);
        transcript.client[16] ^= 1;
        assert(broker(BROOK_PAIR_RECEIVER_CHALLENGE, readyLease.generation, &transcript, sizeof(transcript)) < 0);
        const auto identity = helper.incarnation++;
        assert(broker(BROOK_PAIR_RECEIVER_CURRENT, readyLease.generation, nullptr, 0) < 0);
        helper.incarnation = identity;
        DebugBridgeV3PairedReceiverExiting(&helper);
        assert(DebugBridgeV3LocalCommandsDrained());
    }
    assert(!broker(BROOK_PAIR_RECEIVER_CLAIM, BrookBridgeV3Store, &readyLease, sizeof(readyLease)));
#endif
    revokeBeforeCommand = true;
    assert(Serve(command).size() == BrookBridgeV3DeviceServerBytes + BrookBridgeV3HeaderBytes + BrookBridgeV3TagBytes);
    assert(!revokeBeforeCommand && pairedDispatches == 1);
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    assert(!DebugBridgeV3LocalCommandsDrained());
    assert(broker(BROOK_PAIR_RECEIVER_CURRENT, readyLease.generation, nullptr, 0) < 0);
    assert(!DebugBridgeV3PublishLocalPairing(established));
    DebugBridgeV3PairedReceiverExiting(&helper);
    currentHelper = nullptr;
#endif
    assert(DebugBridgeV3LocalCommandsDrained());
    assert(!DebugBridgeV3Available() && Serve(command).empty());
    assert(Serve(Hello(true)).empty());

}
#else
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

    idle=true;
    const uint64_t started=now;
    assert(Serve("BRK").empty());
    assert(now>=started+5 && now<=started+6);
}
#endif
