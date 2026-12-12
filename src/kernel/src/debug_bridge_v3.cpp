// RTX and legacy-image bridge v3. Generic signed-install (Dell) kernels use
// debug_bridge_v3_generic.cpp instead.
#if !defined(BROOK_GENERIC_INSTALL)
#include "debug_bridge_v3.h"
#include "debug_bridge_v3_keys.h"
#include "debug_bridge_v3_policy.h"
#include "debug_bridge_ro_policy.h"

#include "apic.h"
#include "build_info.h"
#include "debug_epoch.h"
#include "debug_presence.h"
#include "kprintf.h"
#include "monocypher.h"
#include "net.h"
#include "scheduler.h"
#include "strong_random.h"
#include "string.h"
#include "update/bridge_v3.h"
#include "update/payload.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "spinlock.h"
#include "debug_jobs.h"
#include "boot_stick.h"
#include "exec_image.h"
#include "vfs.h"
#include "syscall_internal.h"
#include "user_copy.h"
#include "usb_system.h"
#include "update/debug_pairing_state.h"
#endif
#include "boot_timing_runtime.h"
#include "panic_boot_identity.h"

namespace brook {
namespace {

constexpr uint64_t RequestTimeoutMs = 10000;
constexpr uint64_t ReplyTimeoutMs = 10000;
constexpr uint32_t ReplyBytes = 4096;
constexpr uint32_t ReplyLimit = 2 * 1024 * 1024;
constexpr char ClientMagic[] = "BRKAUTH3";
constexpr char Refusal[] = "BRKREFU3";
constexpr char Banner[] = "=== Brook OS Debug Console ===\r\n";
constexpr char Hex[] = "0123456789abcdef";

struct Operator {
    uint8_t key[32];
    uint8_t id[32];
};
constexpr unsigned OperatorCount = (sizeof(BrookBridgeV3OperatorKeys) - 1) / 65;
static_assert(OperatorCount <= 2 && (sizeof(BrookBridgeV3OperatorKeys) - 1) % 65 == 0);
Operator operators[2]{};
uint8_t bootId[16]{};
char policySha[65]{};
char initrdSha[65]{};
bool authAvailable = false;
// Panic-QR boot identity, the same record the generic bridge publishes.
PanicBootIdentity panicIdentity;
// Suite of the authenticated session that owns the reply writer. Read by
// `bridge hardware caps` so a paired (suite 2) session reports suite 2.
unsigned replySuite = BrookBridgeV3OperatorSuite;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
bool pairingBootReady = false;
SpinLock pairedPolicyLock{};
Operator pairedOperators[debug_pairing::StoreOperators]{};
unsigned pairedOperatorCount = 0;
uint8_t pairedDeviceSeed[32]{};
uint64_t pairedGeneration = 1;
// Boot-scoped owner: the exact checked-volume publication. Zero when no
// policy is installed. Worker exit does not touch it; only revoke or loss
// of the checked volume ends paired Command for this boot.
uint64_t pairedVolume = 0;
uint64_t pairedRevocations = 0;
unsigned pairedCommands = 0, pairedAttached = 0;
bool pairedHelperImage = false;
bool pairedHelpersPinned = false;
bool coexistenceImage = false;
uint8_t pairedHelperDigests[6][32]{};
bool pairedPersistent = false;

struct PairedPolicyGuard {
    PairedPolicyGuard() { SpinLockAcquire(&pairedPolicyLock); }
    ~PairedPolicyGuard() { SpinLockRelease(&pairedPolicyLock); }
};

// Called outside the policy lock: the backing check issues a device ioctl.
uint64_t CheckedPairingVolume()
{
    return pairingBootReady ? UsbSystemPairingCheckedVolume() : 0;
}

static Process* pairedDispatchOwner;
static DebugPairedGrant pairedDispatch;
static bool staticHelperDispatch;

struct PairedCommand : DebugPairedGrant {
    bool attached = false, dispatched = false;
    uint8_t operatorKey[32]{};

    bool CurrentLocked(uint64_t checked) const
    {
        return DebugPairedGrant::Current(pairedGeneration,pairedVolume,checked,pairedOperatorCount!=0);
    }

    bool Current() const
    {
        const uint64_t checked = CheckedPairingVolume();
        PairedPolicyGuard lock;
        return CurrentLocked(checked);
    }

    bool Attach()
    {
        const uint64_t checked = CheckedPairingVolume();
        PairedPolicyGuard lock;
        if (!CurrentLocked(checked)) return false;
        ++pairedAttached;
        attached = true;
        return true;
    }

    bool Dispatch()
    {
        const uint64_t checked = CheckedPairingVolume();
        PairedPolicyGuard lock;
        if (!CurrentLocked(checked)) return false;
        ++pairedCommands;
        dispatched = true;
        return true;
    }

    ~PairedCommand()
    {
        if (!attached && !dispatched) return;
        PairedPolicyGuard lock;
        if (attached && generation==pairedGeneration) --pairedAttached;
        if (dispatched) --pairedCommands;
    }
};
#endif

void EncodeHex(char* out, const uint8_t* bytes, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        out[i * 2] = Hex[bytes[i] >> 4];
        out[i * 2 + 1] = Hex[bytes[i] & 0xf];
    }
    out[count * 2] = '\0';
}

unsigned HexDigit(char digit) { return digit <= '9' ? digit - '0' : digit - 'a' + 10; }

void HashHex(char (&out)[65], const uint8_t* bytes, uint64_t length)
{
    uint8_t hash[32];
    BrookUpdateHash(bytes, length, hash);
    EncodeHex(out, hash, sizeof(hash));
}

bool Nonzero(const uint8_t* bytes, unsigned length)
{
    unsigned any = 0;
    for (unsigned i = 0; i < length; ++i) any |= bytes[i];
    return any != 0;
}

// Authenticated sockets carry a connection-generation cancellation witness.
// Legacy and pre-auth input pass no witness and keep their existing behavior.
bool SessionCurrent(const uint64_t* generation)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(generation) {
        PairedPolicyGuard lock;
        return *generation==pairedGeneration;
    }
#endif
    (void)generation;
    return true;
}

bool ReadExact(int socket, void* destination, uint32_t bytes, uint64_t deadline,
               const uint64_t* generation=nullptr)
{
    auto* out = static_cast<uint8_t*>(destination);
    while (bytes && ApicTickCount() < deadline && SessionCurrent(generation)) {
        const int got = SockRecv(socket, out, bytes, true);
        if (got == -11) {
            SchedulerSleepMs(2);
            continue;
        }
        if (got <= 0 || static_cast<uint32_t>(got) > bytes) return false;
        out += got;
        bytes -= got;
    }
    return !bytes;
}

bool WriteExact(int socket, const void* source, uint32_t bytes, uint64_t deadline, bool local = false)
{
    auto* out = static_cast<const uint8_t*>(source);
    while (bytes && ApicTickCount() < deadline) {
        const int sent = local ? SockSendUntil(socket, out, bytes, deadline) :
                                 SockSendBefore(socket, out, bytes, deadline);
        if (sent <= 0 || static_cast<uint32_t>(sent) > bytes) return false;
        out += sent;
        bytes -= sent;
    }
    return !bytes;
}

struct RawReply {
    int socket;
    uint64_t deadline;
    bool local;
};

int WriteRawReply(void* context, const char* bytes, uint32_t length)
{
    const auto& reply = *static_cast<const RawReply*>(context);
    return WriteExact(reply.socket, bytes, length, reply.deadline, reply.local) ? int(length) : -5;
}

void ServePublicCaps(int socket, char first, bool local, uint64_t deadline)
{
    char command[DebugBridgeV3CommandBytes];
    command[0] = first;
    uint32_t length = 1;
    char next = 0;
    do {
        if (!ReadExact(socket, &next, 1, deadline)) return;
        if (next == '\n') break;
        if (length == sizeof(command) - 1) return;
        command[length++] = next;
    } while (true);
    if (length && command[length - 1] == '\r') --length;
    command[length] = '\0';

    if (!DebugLocalRequestPolicy(command, length).allowed ||
        !WriteExact(socket, Banner, sizeof(Banner) - 1, deadline, local)) return;
    RawReply reply{socket, deadline, local};
    if (!DebugChannelSetReplyWriter(WriteRawReply, &reply, false)) return;
    DebugHandleCommand(command, length);
    DebugChannelClearReplyWriter();
}

struct Session {
    explicit Session(int descriptor) : socket(descriptor) {}
    ~Session()
    {
        crypto_wipe(&incoming, sizeof(incoming));
        crypto_wipe(&outgoing, sizeof(outgoing));
        crypto_wipe(frame, sizeof(frame));
    }

    int socket;
    const uint64_t* generation=nullptr;
    BrookBridgeV3Stream incoming{};
    BrookBridgeV3Stream outgoing{};
    uint64_t replyDeadline = 0;
    uint8_t frame[BrookBridgeV3HeaderBytes + ReplyBytes + BrookBridgeV3TagBytes];
    uint32_t buffered = 0;
    bool failed = false;

    uint8_t* Body() { return frame + BrookBridgeV3HeaderBytes; }

    bool Send(uint8_t type, uint32_t count, uint64_t deadline)
    {
        if (failed || !SessionCurrent(generation)) return false;
        auto* body = Body();
        failed = !BrookBridgeV3Seal(&outgoing, frame, body, body + count, type, body, count) ||
                 !WriteExact(socket, frame, BrookBridgeV3HeaderBytes + count + BrookBridgeV3TagBytes,
                             deadline);
        return !failed;
    }

    bool Flush()
    {
        if (!buffered) return !failed;
        if (!replyDeadline) replyDeadline = ApicTickCount() + ReplyTimeoutMs;
        const uint32_t count = buffered;
        buffered = 0;
        return Send(BrookBridgeV3Data, count, replyDeadline);
    }

    bool Append(const char* bytes, uint32_t length)
    {
        if (!SessionCurrent(generation) || outgoing.bytes + buffered + length > ReplyLimit) failed = true;
        while (length && !failed) {
            const uint32_t available = ReplyBytes - buffered;
            const uint32_t count = length < available ? length : available;
            memcpy(Body() + buffered, bytes, count);
            buffered += count;
            length -= count;
            bytes += count;
            if (buffered == ReplyBytes) Flush();
        }
        return !failed;
    }

    bool Read(uint8_t type, void* plain, uint32_t capacity, uint32_t& length, uint64_t deadline)
    {
        return ReadExact(socket, frame, BrookBridgeV3HeaderBytes, deadline, generation) && frame[0] == type &&
            BrookBridgeV3RecordSize(&incoming, frame, &length) && length <= capacity &&
            ReadExact(socket, Body(), length + BrookBridgeV3TagBytes, deadline, generation) &&
            BrookBridgeV3Open(&incoming, static_cast<uint8_t*>(plain), frame, Body(), length, Body() + length);
    }
};

int WriteEncryptedReply(void* context, const char* bytes, uint32_t length)
{
    return static_cast<Session*>(context)->Append(bytes, length) ? int(length) : -5;
}

struct EphemeralKey {
    uint8_t bytes[32]{};
    ~EphemeralKey() { crypto_wipe(bytes, sizeof(bytes)); }
};

bool Authenticate(Session& session, const uint8_t (&client)[BrookBridgeV3ClientBytes],
                  BrookBridgeV3ClientHello& request, uint64_t deadline)
{
    if (!BrookBridgeV3DecodeClient(&request, client) ||
        request.protocol != BrookBridgeV3Command) return false;

    const auto refused = [&]() {
        WriteExact(session.socket, Refusal, sizeof(Refusal) - 1, deadline);
        return false;
    };
    if (!authAvailable) return refused();
    const Operator* allowed = nullptr;
    for (unsigned i = 0; i < OperatorCount; ++i)
        if (BrookUpdateEqual(operators[i].id, request.operator_id, sizeof(request.operator_id)))
            allowed = &operators[i];
    if (!allowed) return refused();
    const bool currentBoot = !Nonzero(request.boot_id, sizeof(request.boot_id)) ||
        BrookUpdateEqual(bootId, request.boot_id, sizeof(bootId));

    EphemeralKey privateKey;
    BrookBridgeV3ServerHello challenge{};
    if (!StrongRandomBytes(privateKey.bytes, sizeof(privateKey.bytes)) ||
        !Nonzero(privateKey.bytes, sizeof(privateKey.bytes)) ||
        !StrongRandomBytes(challenge.nonce, sizeof(challenge.nonce)) ||
        !Nonzero(challenge.nonce, sizeof(challenge.nonce))) return refused();

    memcpy(challenge.boot_id, bootId, sizeof(bootId));
    crypto_x25519_public_key(challenge.ephemeral, privateKey.bytes);
    uint8_t server[BrookBridgeV3ServerBytes], proof[BrookBridgeV3ProofBytes];
    BrookBridgeV3EncodeServer(server, &challenge);
    // A stale pin may learn the current boot ID from the untrusted challenge,
    // but it cannot get an authenticated READY record or dispatch a command.
    return WriteExact(session.socket, server, sizeof(server), deadline) && currentBoot &&
        ReadExact(session.socket, proof, sizeof(proof), deadline) &&
        BrookBridgeV3Verify(proof, allowed->key, client, server) &&
        BrookBridgeV3Start(&session.incoming, &session.outgoing, privateKey.bytes, request.ephemeral,
                           client, server, proof);
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
// A paired close before the challenge is silent on the wire. Name the reason
// locally (no key or identity bytes), at most once per reason change.
bool PairedRefusal(const char* reason)
{
    static const char* last=nullptr;
    if (reason != last) {
        last = reason;
        KPrintf("BRIDGE_V3_PAIRED refused=%s\n", reason);
    }
    return false;
}

bool AuthenticatePaired(Session& session, const uint8_t (&client)[BrookBridgeV3ClientBytes],
                        BrookBridgeV3ClientHello& request, PairedCommand& grant, uint64_t deadline,
                        const BrookPairedHelperRequest* receiver=nullptr,
                        const DebugPairedGrant* expected=nullptr)
{
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    return false;
#endif
    if (!BrookBridgeV3DecodePairedClient(&request, client))
        return PairedRefusal("decode");
    if(receiver) {
        if(!expected || !BrookPairedHelperIdentity(*receiver,*expected,request))
            return PairedRefusal("receiver_identity");
    } else if(request.protocol!=BrookBridgeV3Command) return PairedRefusal("protocol");
    if (!pairingBootReady) return PairedRefusal("boot_not_ready");
    if (!UsbSystemPairingBackingAvailable()) return PairedRefusal("backing");
    uint8_t key[32]{};
    EphemeralKey deviceSeed;
    const uint64_t checked = CheckedPairingVolume();
    const char* refusal = "operator_unknown";
    {
        PairedPolicyGuard lock;
        if (!pairedOperatorCount) refusal = "no_policy";
        else if (!checked || checked != pairedVolume) refusal = checked ? "volume_mismatch" : "volume";
        const unsigned count = checked && checked == pairedVolume ? pairedOperatorCount : 0;
        for (unsigned i=0;i<count;++i) {
            if (!BrookUpdateEqual(pairedOperators[i].id,request.operator_id,sizeof(request.operator_id)))
                continue;
            memcpy(key,pairedOperators[i].key,sizeof(key));
            memcpy(grant.operatorKey,key,sizeof(key));
            memcpy(deviceSeed.bytes,pairedDeviceSeed,sizeof(deviceSeed.bytes));
            grant.generation=pairedGeneration;
            grant.volume=pairedVolume;
            memcpy(grant.operatorId,request.operator_id,sizeof(grant.operatorId));
            break;
        }
    }
    if (!grant.generation) return PairedRefusal(refusal);
    if(expected && (grant.generation!=expected->generation || grant.volume!=expected->volume))
        return PairedRefusal("receiver_generation");
    EphemeralKey privateKey;
    BrookBridgeV3ServerHello challenge{};
    if (!StrongRandomBytes(privateKey.bytes,sizeof(privateKey.bytes)) ||
        !Nonzero(privateKey.bytes,sizeof(privateKey.bytes)) ||
        !StrongRandomBytes(challenge.nonce,sizeof(challenge.nonce)) ||
        !Nonzero(challenge.nonce,sizeof(challenge.nonce)))
        return false;
    memcpy(challenge.boot_id,bootId,sizeof(bootId));
    crypto_x25519_public_key(challenge.ephemeral,privateKey.bytes);
    uint8_t server[BrookBridgeV3DeviceServerBytes], proof[BrookBridgeV3ProofBytes];
    // The signed challenge permits the pinned client to learn a new boot.
    // Only an exact boot pin qualifies for READY or command dispatch.
    return BrookBridgeV3ProveDevice(server,&challenge,client,deviceSeed.bytes) &&
        grant.Current() && WriteExact(session.socket,server,sizeof(server),deadline) &&
        BrookUpdateEqual(bootId,request.boot_id,sizeof(bootId)) &&
        ReadExact(session.socket,proof,sizeof(proof),deadline) &&
        BrookBridgeV3VerifyPaired(proof,key,client,server) &&
        grant.Current() && UsbSystemPairingBackingAvailable() &&
        BrookBridgeV3StartPaired(&session.incoming,&session.outgoing,privateKey.bytes,
                               request.ephemeral,client,server,proof);
}
#endif

}

void DebugBridgeV3Initialize()
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    pairingBootReady = false;
#endif
    HashHex(policySha, reinterpret_cast<const uint8_t*>(BrookBridgeV3OperatorKeys),
            sizeof(BrookBridgeV3OperatorKeys) - 1);
    for (unsigned i = 0; i < OperatorCount; ++i) {
        auto& entry = operators[i];
        const char* hex = BrookBridgeV3OperatorKeys + i * 65;
        for (unsigned j = 0; j < sizeof(entry.key); ++j)
            entry.key[j] = static_cast<uint8_t>((HexDigit(hex[j * 2]) << 4) | HexDigit(hex[j * 2 + 1]));
        BrookBridgeV3OperatorId(entry.id, entry.key);
    }
    if (StrongRandomBytes(bootId, sizeof(bootId)) && Nonzero(bootId, sizeof(bootId))) {
        char epoch[33];
        EncodeHex(epoch, bootId, sizeof(bootId));
        const bool identityReady = DebugEpochInitialize(epoch) && DebugEpochMatches(epoch);
        authAvailable = identityReady && OperatorCount;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        pairingBootReady = identityReady;
#endif
    }
    BootVerifiedKernel verified{};
    if (authAvailable && BootTimingHandoffVerifiedKernel(&verified))
        panicIdentity.Publish(verified, bootId, true);
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16])
{
    if (!pairingBootReady || !UsbSystemPairingBackingAvailable()) return false;
    memcpy(out,bootId,sizeof(bootId));
    return true;
}

bool DebugBridgeV3ReadPairedOwner(DebugBridgeV3PairedOwner& out)
{
    out={};
    const uint64_t checked=CheckedPairingVolume();
    if (!checked) return false;
    memcpy(out.boot,bootId,sizeof(bootId));
    out.volume=checked;
    PairedPolicyGuard lock;
    out.revocations=pairedRevocations;
    return true;
}

bool DebugBridgeV3PublishPairedPolicy(const debug_pairing::StoreState& state,
                                      const DebugBridgeV3PairedOwner& owner,bool persistent)
{
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    return false;
#endif
    if (!pairingBootReady || !BrookUpdateEqual(owner.boot,bootId,sizeof(bootId)) ||
        !debug_pairing::ValidStoreState(state) || !state.enabled || !state.count)
        return false;
    Operator verified[debug_pairing::StoreOperators]{};
    for (unsigned i=0;i<state.count;++i) {
        if (!crypto_eddsa_public_key_is_valid(state.operatorKey[i])) return false;
        memcpy(verified[i].key,state.operatorKey[i],sizeof(verified[i].key));
        BrookBridgeV3OperatorId(verified[i].id,verified[i].key);
    }
    const uint64_t checked=CheckedPairingVolume();
    if (!checked || owner.volume!=checked) return false;
    PairedPolicyGuard lock;
    // A replacement needs an explicit revoke first; a revoke after the
    // owner was read voids this publication.
    if (pairedCommands || pairedOperatorCount || pairedVolume ||
        owner.revocations!=pairedRevocations || pairedGeneration >= ~uint64_t{0}-1) return false;
    memcpy(pairedOperators,verified,sizeof(pairedOperators));
    memcpy(pairedDeviceSeed,state.deviceSeed,sizeof(pairedDeviceSeed));
    pairedOperatorCount=state.count;
    pairedPersistent=persistent;
    pairedVolume=checked;
    ++pairedGeneration;
    return true;
}

bool DebugBridgeV3DisconnectPaired(uint64_t expectedGeneration)
{
    {
        PairedPolicyGuard lock;
        if(!pairedAttached || !expectedGeneration || pairedGeneration!=expectedGeneration ||
           pairedGeneration==~uint64_t{0})return false;
        ++pairedGeneration;
        pairedAttached=0;
    }
#if !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    RtxPairingReportDisconnection();
#endif
    return true;
}

void DebugBridgeV3RevokeLocalPairing()
{
    {
        PairedPolicyGuard lock;
        pairedAttached=0;
        pairedOperatorCount=0;
        pairedPersistent=false;
        pairedVolume=0;
        crypto_wipe(pairedOperators,sizeof(pairedOperators));
        crypto_wipe(pairedDeviceSeed,sizeof(pairedDeviceSeed));
        if (pairedGeneration != ~uint64_t{0}) ++pairedGeneration;
        if (pairedRevocations != ~uint64_t{0}) ++pairedRevocations;
    }
#if !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    RtxPairingReportDisconnection();
#endif
}

bool DebugBridgeV3LocalCommandsDrained()
{
    PairedPolicyGuard lock;
    return pairedCommands==0;
}

bool DebugBridgeV3ReadPairedStatus(BrookDebugPairingUiStatus& out)
{
    const uint64_t checked = CheckedPairingVolume();
    PairedPolicyGuard lock;
    if(!pairedOperatorCount || !checked || checked!=pairedVolume)return false;
    out.state=BROOK_DEBUG_PAIRING_PAIRED;
    out.generation=pairedGeneration;
    out.operator_count=pairedOperatorCount;
    out.flags=(pairedPersistent?BROOK_DEBUG_PAIRING_PERSISTENT:0) |
        (pairedAttached?BROOK_DEBUG_PAIRING_CONNECTED:0);
    for(unsigned i=0;i<pairedOperatorCount;++i)
        HashHex(out.fingerprint[i],pairedOperators[i].key,sizeof(pairedOperators[i].key));
    return true;
}

// Run from BootStickConfigure before loading modules or starting user work.
// The booted INITRD is the source of truth; later opens of mutable names
// cannot establish trust. Verify the exact executable snapshot at launch.
void DebugBridgeV3PinPairedHelpers()
{
    if(auto* marker=VfsOpen("/etc/paired-helper-coexistence",VFS_O_STREAM)) {
        VfsClose(marker);
        coexistenceImage=true;
    }
    if(auto* marker=VfsOpen("/etc/paired-hardware-helpers",VFS_O_STREAM)) {
        VfsClose(marker);
        pairedHelperImage=true;
    }
    if(!pairedHelperImage || (coexistenceImage && OperatorCount!=1))return;
    constexpr const char* paths[]={"/boot/HWRTXUP.ELF","/boot/HWBULK.ELF","/boot/HWBULKZ.ELF",
                                  "/boot/HWRTXUP2.ELF","/boot/HWBULK2.ELF","/boot/HWBULKZ2.ELF"};
    for(unsigned i=0;i<(coexistenceImage?6u:3u);++i) {
        Vnode* node=nullptr;
        VnodeStat stat{};
        char resolved[32]{};
        int error=VfsOpenExecutable(paths[i],&node,resolved,sizeof(resolved));
        ExecutableImage image{};
        if(!error && (VfsStat(node,&stat) || stat.isDir || stat.uid || stat.gid ||
           !stat.size || stat.size>(8u<<20) || PairedHelperImageKind(resolved)!=PairedHelperImage(i+1)))error=-13;
        if(!error)error=ReadExecutableImage(node,&image);
        if(node)VfsClose(node);
        char interpreter[2]{};
        if(!error && (image.size!=stat.size || !ElfValidateMainImage(image.data,image.size) ||
           ElfIsIa32Executable(image.data,image.size) ||
           !ElfMainInterpreter(image.data,image.size,interpreter,sizeof(interpreter)) || interpreter[0]))error=-13;
        if(!error)BrookUpdateHash(image.data,image.size,pairedHelperDigests[i]);
        FreeExecutableImage(&image);
        if(error) {
            KPrintf("BRIDGE_V3_PAIRED helper image refused at boot index=%u\n",i);
            return;
        }
    }
    pairedHelpersPinned=true;
}

bool DebugBridgeV3PairedHelperImage() { return pairedHelperImage || coexistenceImage; }
bool DebugBridgeV3PairedHelpersReady() { return pairedHelpersPinned; }
bool DebugBridgeV3HelperCoexistenceImage() { return coexistenceImage; }

PairedHelperImage DebugBridgeV3CheckPairedHelperImage(const char* resolved,const ExecutableImage& image)
{
    const auto kind=PairedHelperImageKind(resolved);
    if(!pairedHelpersPinned || !HelperSuite(kind,coexistenceImage) || !image.data || !image.size ||
       image.size>(8u<<20))return PairedHelperImage::None;
    uint8_t digest[32]{};
    BrookUpdateHash(image.data,image.size,digest);
    return BrookUpdateEqual(digest,pairedHelperDigests[unsigned(kind)-1],sizeof(digest))?kind:PairedHelperImage::None;
}

void DebugBridgeV3HelperDrained()
{
    PairedPolicyGuard lock;
    --pairedCommands;
}

bool DebugBridgeV3CopyJobGrant(DebugPairedGrant& out,bool& staticHelper)
{
    const auto* self=ProcessCurrent();
    if(!self || __atomic_load_n(&pairedDispatchOwner,__ATOMIC_ACQUIRE)!=self)return false;
    out=pairedDispatch;
    staticHelper=staticHelperDispatch;
    return true;
}

static int64_t ReadPairedStickStatus(Process* process,uint64_t output,uint64_t outputLength)
{
    // A local invocation uses the existing CLI, including on older images.
    if(!process || !process->debugJobId)return -95;
    if(!output || outputLength!=sizeof(BrookPairedStickStatus))return -22;
    KernelOperationGuard held(process);
    PairedCommand current;
    if(!pairedHelpersPinned || !DebugJobPairedStickStatusGrant(*process,current) || !current.Dispatch())
        return -13;
    BrookPairedStickStatus status{};
    const int result=BootStickReadPairedStatus(status);
    if(result)return result;
    if(!current.Current())return -13;
    if(!CopyToUser(output,&status,sizeof(status)))return -14;
    if(current.Current())return 0;
    status={};
    (void)CopyToUser(output,&status,sizeof(status));
    return -13;
}

int64_t DebugBridgeV3PairedHelper(uint64_t operation,uint64_t descriptor,uint64_t argument,
                                 uint64_t length,uint64_t output,uint64_t outputLength)
{
    auto* process=ProcessCurrent();
    if(operation==BROOK_PAIRED_HELPER_STATUS)
        return descriptor || argument || length ? -22 : ReadPairedStickStatus(process,output,outputLength);
    if(!pairedHelpersPinned || !process || !argument || length!=sizeof(BrookPairedHelperRequest) ||
       operation>BROOK_PAIRED_HELPER_DISPATCH)return -22;
    KernelOperationGuard held(process);
    BrookPairedHelperRequest receiver{};
    if(!CopyFromUser(&receiver,argument,sizeof(receiver)))return -14;
    if(Nonzero(receiver.reserved,sizeof(receiver.reserved)) ||
       !BrookUpdateEqual(receiver.boot,bootId,sizeof(bootId)))return -13;
    DebugPairedGrant expected;
    if(!DebugJobPairedReceiver(*process,receiver,expected,uint32_t(operation),false))return -13;
    PairedCommand current;
    static_cast<DebugPairedGrant&>(current)=expected;
    if(!current.Current())return -13;
    if(operation!=BROOK_PAIRED_HELPER_AUTHENTICATE) {
        if(descriptor || output || outputLength)return -22;
        if(operation==BROOK_PAIRED_HELPER_CHECK)return 0;
        if(operation==BROOK_PAIRED_HELPER_PREPARE) {
            if(!current.Dispatch() ||
               !DebugJobPairedReceiver(*process,receiver,expected,BROOK_PAIRED_HELPER_PREPARE,true))return -13;
            // Every prepared helper owns this drain vote until process exit.
            current.dispatched=false;
            return 0;
        }
        if(!BrookPairedHelperCanDispatch(receiver))return -13;
        return DebugJobPairedReceiver(*process,receiver,expected,BROOK_PAIRED_HELPER_DISPATCH,true)?0:-13;
    }
    if(descriptor>0x7fffffff || !output || outputLength!=sizeof(BrookPairedHelperStreams))return -22;
    FdRef fd(process,static_cast<int>(descriptor));
    if(!fd || fd->type!=FdType::Socket || !fd->handle)return -9;
    const int socket=static_cast<int>(reinterpret_cast<uintptr_t>(fd->handle))-1;
    uint16_t port=0;
    SockGetLocal(socket,nullptr,&port);
    if(ntohs(port)!=1233u+receiver.protocol)return -13;
    const uint64_t deadline=ApicTickCount()+4000;
    uint8_t client[BrookBridgeV3ClientBytes];
    Session session(socket);
    BrookBridgeV3ClientHello request{};
    if(!ReadExact(socket,client,sizeof(client),deadline) ||
       !AuthenticatePaired(session,client,request,current,deadline,&receiver,&expected) ||
       !current.Current() ||
       !DebugJobPairedReceiver(*process,receiver,expected,BROOK_PAIRED_HELPER_AUTHENTICATE,true))
        return -13;
    BrookPairedHelperStreams streams{};
    const auto exportStream=[](BrookPairedHelperStream& to,const BrookBridgeV3Stream& from) {
        memcpy(to.key,from.key,sizeof(to.key));
        memcpy(to.nonce_prefix,from.nonce_prefix,sizeof(to.nonce_prefix));
        memcpy(to.transcript,from.transcript,sizeof(to.transcript));
    };
    exportStream(streams.incoming,session.incoming);
    exportStream(streams.outgoing,session.outgoing);
    const bool copied=CopyToUser(output,&streams,sizeof(streams));
    crypto_wipe(&streams,sizeof(streams));
    return copied?0:-14;
}

bool DebugBridgeV3PairedPolicyActive()
{
    PairedPolicyGuard lock;
    return pairedOperatorCount!=0;
}
#endif

void DebugBridgeV3LogBoot()
{
    char epoch[33];
    EncodeHex(epoch, bootId, sizeof(bootId));
    KPrintf("BRIDGE_V3_LOCAL build=%s boot_id=%s operators=%u ready=%u\n",
            BuildGitHash(), epoch, OperatorCount, authAvailable ? 1u : 0u);
    KPrintf("BRIDGE_V3_LOCAL policy_sha256=%s\n", policySha);
    KPrintf("BRIDGE_V3_LOCAL initrd_sha256=%s\n", initrdSha[0] ? initrdSha : "unavailable");
}

void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length)
{
    if (bytes && length) HashHex(initrdSha, bytes, length);
}

unsigned DebugBridgeV3OperatorKeyCount() { return OperatorCount; }
unsigned DebugBridgeV3ReplySuite() { return __atomic_load_n(&replySuite, __ATOMIC_ACQUIRE); }
bool DebugBridgeV3Available() { return authAvailable; }
uint32_t DebugBridgeV3AppendBootIdentity(uint8_t* out, uint32_t capacity) { return panicIdentity.Append(out, capacity); }
const char* DebugBridgeV3PolicySha256() { return policySha; }
const char* DebugBridgeV3InitrdSha256() { return initrdSha; }

void DebugBridgeV3Serve(int socket,uint32_t peerAddress,bool local,uint64_t helloDeadline,bool readOnly)
{
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    return;
#endif
    uint8_t client[BrookBridgeV3ClientBytes];
    if (!ReadExact(socket, client, 1, helloDeadline)) return;
    if (client[0] != ClientMagic[0]) {
        if (!readOnly && (client[0] == '@' || client[0] == 'b'))
            ServePublicCaps(socket, static_cast<char>(client[0]), local, helloDeadline);
        return;
    }
    constexpr uint32_t magicBytes = sizeof(ClientMagic) - 1;
    if (local || !ReadExact(socket, client + 1, magicBytes - 1, helloDeadline) ||
        memcmp(client, ClientMagic, magicBytes) ||
        !ReadExact(socket, client + magicBytes, sizeof(client) - magicBytes, helloDeadline)) return;

    Session session(socket);
    BrookBridgeV3ClientHello request{};
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    const bool paired=client[9]==BrookBridgeV3DeviceIdentitySuite;
    PairedCommand grant;
    if (paired) {
        if (!AuthenticatePaired(session,client,request,grant,helloDeadline) ||
            !grant.Current() || !UsbSystemPairingBackingAvailable())
            return;
        session.generation=&grant.generation;
    } else
#endif
    if (!Authenticate(session,client,request,helloDeadline)) return;
    if (!session.Send(BrookBridgeV3Ready,0,helloDeadline)) return;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    if(paired) {
        if(!grant.Attach())return;
        RtxPairingReportConnection(grant.generation,grant.operatorKey);
    }
#endif

    const uint64_t requestDeadline = ApicTickCount() + RequestTimeoutMs;
    char command[DebugBridgeV3CommandBytes];
    uint32_t length = 0, endLength = 0;
    if (!session.Read(BrookBridgeV3Data, command, sizeof(command), length, requestDeadline) ||
        !DebugBridgeV3CommandAllowed(command, length, request.operation) ||
        !session.Read(BrookBridgeV3End, nullptr, 0, endLength, requestDeadline)) return;
    command[--length] = '\0';

#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if (paired && !grant.Dispatch()) {
        crypto_wipe(command,sizeof(command));
        return;
    }
#endif
    if (!DebugChannelSetReplyWriter(WriteEncryptedReply,&session,true,readOnly))return;
    unsigned suite=BrookBridgeV3OperatorSuite;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if (paired) suite=BrookBridgeV3DeviceIdentitySuite;
#endif
    __atomic_store_n(&replySuite,suite,__ATOMIC_RELEASE);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    const bool publishHelperDispatch=!readOnly && (paired || (coexistenceImage && pairedHelpersPinned));
    if(publishHelperDispatch) {
        pairedDispatch=grant;
        // Exactly one static key is pinned on coexistence images. The original
        // legacy binary authenticates the same key on its own receiver socket.
        staticHelperDispatch=!paired;
        __atomic_store_n(&pairedDispatchOwner,ProcessCurrent(),__ATOMIC_RELEASE);
    }
#endif
    const char* body=command+1;
    while(*body>='0' && *body<='9')++body;
    if(readOnly && DebugRoClassify(body+1)==DebugRoKind::Denied) {
        // Preserve the request envelope for typed client-side refusal handling.
        static constexpr char begin[]="BRIDGE_BEGIN ",end[]="BRIDGE_END ";
        static constexpr char error[]="\n{\"ro_error\":\"Operation unavailable on read-only bridge\"}\n";
        session.Append(begin,sizeof(begin)-1);
        session.Append(command+1,static_cast<uint32_t>(body-command-1));
        session.Append(error,sizeof(error)-1);
        session.Append(end,sizeof(end)-1);
        session.Append(command+1,static_cast<uint32_t>(body-command-1));
        session.Append("\n",1);
    }else {
        const bool presence=!readOnly && request.operation==1;
        if(presence)DebugPresenceRequestBegin(peerAddress);
        DebugHandleCommand(command,length);
        if(presence)DebugPresenceRequestEnd();
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(publishHelperDispatch) {
        __atomic_store_n(&pairedDispatchOwner,nullptr,__ATOMIC_RELEASE);
        pairedDispatch={};
        staticHelperDispatch=false;
    }
#endif
    __atomic_store_n(&replySuite,unsigned(BrookBridgeV3OperatorSuite),__ATOMIC_RELEASE);
    DebugChannelClearReplyWriter();
    if(session.Flush())session.Send(BrookBridgeV3End,0,session.replyDeadline);
    crypto_wipe(command, sizeof(command));
}

}
#endif // !BROOK_GENERIC_INSTALL
