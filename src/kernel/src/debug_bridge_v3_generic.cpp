// Generic signed-install (Dell) bridge v3: operator allowlist from the boot
// policy, generic local pairing, Dell receivers and the recovery log. The
// RTX/legacy bridge is debug_bridge_v3.cpp; exactly one of the two files
// has a body in any kernel build.
#if defined(BROOK_GENERIC_INSTALL)
#include "debug_bridge_v3.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "boot_protocol/boot_install_policy.h"
#include "boot_timing_runtime.h"
#include "debug_hardware.h"
#include "spinlock.h"
#include "update/debug_pairing_state.h"
#include "panic_boot_identity.h"
#else
#include "debug_bridge_v3_keys.h"
#endif
#include "debug_bridge_v3_policy.h"
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
#include "../../shared/brook_debug_pairing_receiver.h"
#include "dell_update_command.h"
#include "debug_jobs.h"
#include "generic_esp_publication.h"
#include "memory/virtual_memory.h"
#include "syscall_internal.h"
#include "exec_image.h"
#include "shutdown.h"
#include "vfs.h"
#include "vfs_path.h"
#include "process.h"
#include "user_copy.h"
#endif

#include "apic.h"
#include "build_info.h"
#include "debug_overlay.h"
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

namespace brook {
namespace {

constexpr uint64_t RequestTimeoutMs = 10000;
constexpr uint64_t ReplyTimeoutMs = 10000;
constexpr uint32_t ReplyBytes = 4096;
constexpr uint32_t ReplyLimit = 2 * 1024 * 1024;
constexpr char ClientMagic[] = "BRKAUTH3";
constexpr char Refusal[] = "BRKREFU3";
#if !defined(BROOK_GENERIC_INSTALL)
constexpr char Banner[] = "=== Brook OS Debug Console ===\r\n";
#endif
constexpr char Hex[] = "0123456789abcdef";

struct Operator {
    uint8_t key[32];
    uint8_t id[32];
};
#if defined(BROOK_GENERIC_INSTALL)
unsigned OperatorCount = 0;
bool recoveryLogOnly = false;
bool pairingBootIdentityReady = false;
PanicBootIdentity panicIdentity{};
#else
constexpr unsigned OperatorCount = (sizeof(BrookBridgeV3OperatorKeys) - 1) / 65;
static_assert(OperatorCount <= 2 && (sizeof(BrookBridgeV3OperatorKeys) - 1) % 65 == 0);
#endif
Operator operators[2]{};
uint8_t bootId[16]{};
char policySha[65]{};
char initrdSha[65]{};
#if defined(BROOK_GENERIC_INSTALL)
uint8_t measuredInitrdSha[32]{};
uint64_t measuredInitrdBytes = 0;
#endif
bool authAvailable = false;

#if defined(BROOK_GENERIC_INSTALL)
IrqSpinLock commandPolicyLock{};
bool localOverride = false;
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
bool missingLocalPolicy = false;

struct ReceiverLease {
    uint64_t generation, incarnation;
    uint16_t pid;
    uint8_t protocol, suite;
};
ReceiverLease receivers[4]{};

struct DellReceiverRecord {
    DellReceiverLease lease{};
    uint8_t client[BrookBridgeV3ClientBytes]{}, server[BrookBridgeV3ServerBytes]{};
};
DellReceiverPin dellPins[2]{};
DellReceiverRecord dellReceivers[4]{};

bool ReceiversDrained()
{
    for (const auto& lease : receivers) if (lease.incarnation) return false;
    for (const auto& record : dellReceivers)
        if (record.lease.phase != DellReceiverLease::Phase::Empty) return false;
    return true;
}
#endif
Operator localOperators[debug_pairing::StoreOperators]{};
unsigned localCount = 0;
uint8_t localDeviceSeed[32]{};
uint64_t commandGeneration = 1;
unsigned activeCommands = 0;

unsigned CurrentSuite()
{
    if (localOverride) return localCount ? BrookBridgeV3DeviceIdentitySuite : 0;
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    if (!recoveryLogOnly && !missingLocalPolicy) return 0;
#endif
    return authAvailable ? BrookBridgeV3OperatorSuite : 0;
}

struct PolicyLock {
    uint64_t flags = IrqSpinLockAcquire(&commandPolicyLock);
    ~PolicyLock() { IrqSpinLockRelease(&commandPolicyLock, flags); }
};

struct CommandGrant {
    uint64_t generation = 0;
    bool active = false;
    bool IsCurrent() const
    {
        PolicyLock lock;
        return generation && generation != ~uint64_t{0} && generation == commandGeneration;
    }
    bool Dispatch()
    {
        PolicyLock lock;
        if (!generation || generation == ~uint64_t{0} || generation != commandGeneration) return false;
        ++activeCommands;
        active = true;
        return true;
    }
    ~CommandGrant()
    {
        if (!active) return;
        PolicyLock lock;
        --activeCommands;
    }
};

#else

struct CommandGrant {
    bool IsCurrent() const { return true; }
    bool Dispatch() const { return true; }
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

#if !defined(BROOK_GENERIC_INSTALL)
unsigned HexDigit(char digit) { return digit <= '9' ? digit - '0' : digit - 'a' + 10; }
#endif

void HashHex(char (&out)[65], const uint8_t* bytes, uint64_t length)
{
    uint8_t hash[32];
    BrookUpdateHash(bytes, length, hash);
    EncodeHex(out, hash, sizeof(hash));
}

#if defined(BROOK_GENERIC_INSTALL)
void PublishPanicBootIdentity()
{
    BootVerifiedKernel verified{};
    if (BootTimingHandoffVerifiedKernel(&verified))
        panicIdentity.Publish(verified, bootId, true);
}
#endif

bool Nonzero(const uint8_t* bytes, unsigned length)
{
    unsigned any = 0;
    for (unsigned i = 0; i < length; ++i) any |= bytes[i];
    return any != 0;
}

bool InitializeBootIdentity()
{
    uint8_t random[sizeof(bootId)]{};
    if (!StrongRandomBytes(random, sizeof(random)) || !Nonzero(random, sizeof(random))) return false;
    char epoch[33];
    EncodeHex(epoch, random, sizeof(random));
    if (!DebugEpochInitialize(epoch) || !DebugEpochMatches(epoch)) return false;
    memcpy(bootId, random, sizeof(bootId));
    return true;
}

bool ReadExact(int socket, void* destination, uint32_t bytes, uint64_t deadline)
{
    auto* out = static_cast<uint8_t*>(destination);
    while (bytes && ApicTickCount() < deadline) {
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

#if !defined(BROOK_GENERIC_INSTALL)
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
#endif

struct Session {
    explicit Session(int descriptor) : socket(descriptor) {}
    ~Session()
    {
        crypto_wipe(&incoming, sizeof(incoming));
        crypto_wipe(&outgoing, sizeof(outgoing));
        crypto_wipe(frame, sizeof(frame));
    }

    int socket;
    BrookBridgeV3Stream incoming{};
    BrookBridgeV3Stream outgoing{};
    uint64_t replyDeadline = 0;
    uint8_t frame[BrookBridgeV3HeaderBytes + ReplyBytes + BrookBridgeV3TagBytes];
    uint32_t buffered = 0;
    bool failed = false;

    uint8_t* Body() { return frame + BrookBridgeV3HeaderBytes; }

    bool Send(uint8_t type, uint32_t count, uint64_t deadline)
    {
        if (failed) return false;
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
        if (outgoing.bytes + buffered + length > ReplyLimit) failed = true;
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
        return ReadExact(socket, frame, BrookBridgeV3HeaderBytes, deadline) && frame[0] == type &&
            BrookBridgeV3RecordSize(&incoming, frame, &length) && length <= capacity &&
            ReadExact(socket, Body(), length + BrookBridgeV3TagBytes, deadline) &&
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
                  BrookBridgeV3ClientHello& request, CommandGrant& grant, uint64_t deadline)
{
    const auto refused = [&]() {
        WriteExact(session.socket, Refusal, sizeof(Refusal) - 1, deadline);
        return false;
    };
    uint8_t key[32]{};
    bool paired = false, allowed = false;
    EphemeralKey deviceSeed;
#if defined(BROOK_GENERIC_INSTALL)
    {
        PolicyLock lock;
        const unsigned suite = CurrentSuite();
        if (suite && suite == client[9]) {
            paired = suite == BrookBridgeV3DeviceIdentitySuite;
            const bool valid = paired ? BrookBridgeV3DecodePairedClient(&request, client) :
                BrookBridgeV3DecodeClient(&request, client);
            if (valid && request.protocol == BrookBridgeV3Command) {
                const auto* keys = paired ? localOperators : operators;
                const unsigned count = paired ? localCount : OperatorCount;
                for (unsigned i = 0; i < count; ++i) {
                    if (!BrookUpdateEqual(keys[i].id, request.operator_id, sizeof(request.operator_id)))
                        continue;
                    memcpy(key, keys[i].key, sizeof(key));
                    grant.generation = commandGeneration;
                    if (paired) memcpy(deviceSeed.bytes, localDeviceSeed, sizeof(localDeviceSeed));
                    allowed = true;
                    break;
                }
            }
        }
    }
#else
    (void)grant;
    if (!BrookBridgeV3DecodeClient(&request, client) ||
        request.protocol != BrookBridgeV3Command) return false;
    if (authAvailable)
        for (unsigned i = 0; i < OperatorCount; ++i)
            if (BrookUpdateEqual(operators[i].id, request.operator_id, sizeof(request.operator_id))) {
                memcpy(key, operators[i].key, sizeof(key));
                allowed = true;
                break;
            }
#endif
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
    uint8_t server[BrookBridgeV3DeviceServerBytes], proof[BrookBridgeV3ProofBytes];
    if (paired) {
        if (!BrookBridgeV3ProveDevice(server, &challenge, client, deviceSeed.bytes)) return refused();
        return WriteExact(session.socket, server, sizeof(server), deadline) && currentBoot &&
            ReadExact(session.socket, proof, sizeof(proof), deadline) &&
            BrookBridgeV3VerifyPaired(proof, key, client, server) &&
            BrookBridgeV3StartPaired(&session.incoming, &session.outgoing, privateKey.bytes,
                                    request.ephemeral, client, server, proof);
    }
    BrookBridgeV3EncodeServer(server, &challenge);
    return WriteExact(session.socket, server, BrookBridgeV3ServerBytes, deadline) && currentBoot &&
        ReadExact(session.socket, proof, sizeof(proof), deadline) &&
        BrookBridgeV3Verify(proof, key, client, server) &&
        BrookBridgeV3Start(&session.incoming, &session.outgoing, privateKey.bytes, request.ephemeral,
                           client, server, proof);
}

#if defined(BROOK_GENERIC_INSTALL)
void ReplyRecoveryLog(Session& session, const RecoveryLogRequest& request,
                      const char* token, const char* epoch)
{
    auto marker = [&](const char* name) {
        session.Append(name, static_cast<uint32_t>(strlen(name)));
        session.Append(token, request.tokenBytes);
        session.Append("\n", 1);
    };
    marker("BRIDGE_BEGIN ");
    if (request.op == RecoveryLogOp::Caps) {
        constexpr char prefix[] =
            "{\"hardware_api\":1,\"logs_api\":1,\"boot_guard\":true,\"auth_version\":3,\"auth_suite\":1,"
            "\"auth_ready\":true,\"recovery_only\":true,\"boot_id\":\"";
        session.Append(prefix, sizeof(prefix) - 1);
        session.Append(epoch, 32);
        session.Append("\"}\n", 3);
    } else {
        if (!DebugChannelSetReplyWriter(WriteEncryptedReply, &session, true)) return;
        DebugHardwareLogsReply(request.cursor, request.limit, true);
        DebugChannelClearReplyWriter();
    }
    marker("BRIDGE_END ");
    if (session.Flush()) session.Send(BrookBridgeV3End, 0, session.replyDeadline);
}
#endif

}

#if defined(BROOK_GENERIC_INSTALL)
static void InitializeGeneric(const uint8_t (*keys)[32], unsigned count, bool recovery)
{
    authAvailable = false;
    localOverride = false;
    localCount = 0;
    crypto_wipe(localOperators, sizeof(localOperators));
    crypto_wipe(localDeviceSeed, sizeof(localDeviceSeed));
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    missingLocalPolicy = false;
#endif
    recoveryLogOnly = recovery;
    OperatorCount = 0;
    memset(operators, 0, sizeof(operators));
    memset(bootId, 0, sizeof(bootId));
    policySha[0] = '\0';
    // Keyless normal startup needs a boot ID before creating the local QR.
    // A usable boot identity gives no operator permission and opens no socket.
    const bool identityReady = (!recovery || count) && InitializeBootIdentity();
    pairingBootIdentityReady = !recovery && identityReady;
    if (!identityReady || !count) return;
    for (unsigned i = 0; i < count; ++i)
        if (!crypto_eddsa_public_key_is_valid(keys[i])) return;

    static_assert(sizeof(operators) / sizeof(operators[0]) == BootInstallMaxOperators);
    OperatorCount = count;
    char canonicalKeys[BootInstallMaxOperators * 65]{};
    for (unsigned i = 0; i < OperatorCount; ++i) {
        auto& entry = operators[i];
        memcpy(entry.key, keys[i], sizeof(entry.key));
        BrookBridgeV3OperatorId(entry.id, entry.key);
        EncodeHex(canonicalKeys + i * 65, entry.key, sizeof(entry.key));
        canonicalKeys[i * 65 + 64] = '\n';
    }
    HashHex(policySha, reinterpret_cast<const uint8_t*>(canonicalKeys), OperatorCount * 65);
    authAvailable = true;
    PublishPanicBootIdentity();
}
#else
void DebugBridgeV3Initialize()
{
    HashHex(policySha, reinterpret_cast<const uint8_t*>(BrookBridgeV3OperatorKeys),
            sizeof(BrookBridgeV3OperatorKeys) - 1);
    for (unsigned i = 0; i < OperatorCount; ++i) {
        auto& entry = operators[i];
        const char* hex = BrookBridgeV3OperatorKeys + i * 65;
        for (unsigned j = 0; j < sizeof(entry.key); ++j)
            entry.key[j] = static_cast<uint8_t>((HexDigit(hex[j * 2]) << 4) | HexDigit(hex[j * 2 + 1]));
        BrookBridgeV3OperatorId(entry.id, entry.key);
    }
    authAvailable = InitializeBootIdentity() && OperatorCount;
}
#endif

#if defined(BROOK_GENERIC_INSTALL)
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16])
{
    if (!pairingBootIdentityReady) return false;
    memcpy(out, bootId, sizeof(bootId));
    return true;
}

#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
namespace {

bool ReceiverPathAllows(const Process& child, unsigned protocol)
{
    const char* path = child.exePath;
    constexpr char boot[] = "/boot/", installed[] = "/nix/boot/";
    if (!strncmp(path, boot, sizeof(boot) - 1)) path += sizeof(boot) - 1;
    else if (!strncmp(path, installed, sizeof(installed) - 1)) path += sizeof(installed) - 1;
    else return false;
    switch (protocol) {
        case BrookBridgeV3Update:
            return !strcmp(path, "HWUPDATE.ELF") || !strcmp(path, "HWUPSYS.ELF") || !strcmp(path, "HWRTXUP.ELF");
        case BrookBridgeV3Bulk:
            return !strcmp(path, "HWBULK.ELF") || !strcmp(path, "HWBULKZ.ELF");
        case BrookBridgeV3Store:
            return !strcmp(path, "HWSTORE.ELF");
        default:
            return false;
    }
}

ReceiverLease* FindReceiver(const Process& proc)
{
    for (auto& lease : receivers)
        if (lease.incarnation == proc.incarnation && lease.pid == proc.pid) return &lease;
    return nullptr;
}

bool CurrentReceiver(const ReceiverLease* lease, uint64_t generation)
{
    return lease && lease->generation == generation && generation == commandGeneration &&
        lease->suite == CurrentSuite();
}

DellReceiverProcess DellOwner(const Process& proc)
{
    return {proc.incarnation, proc.debugJobId, proc.pid, proc.tgid,
            !proc.euid && !proc.userNamespace};
}

DellReceiverRecord* FindDellReceiver(const Process& proc)
{
    for (auto& record : dellReceivers)
        if (record.lease.Owns(DellOwner(proc))) return &record;
    return nullptr;
}

bool DellCurrent(const DellReceiverRecord* record, const Process& proc)
{
    return record && record->lease.Current(DellOwner(proc), commandGeneration, ApicTickCount(),
                                           CurrentSuite(), recoveryLogOnly);
}

const Operator* MeasuredDellOperator(const uint8_t (&id)[32])
{
    if (!pairingBootIdentityReady || recoveryLogOnly || CurrentSuite() != BrookBridgeV3OperatorSuite)
        return nullptr;
    for (unsigned i = 0; i < OperatorCount; ++i)
        if (BrookUpdateEqual(operators[i].id, id, sizeof(id))) return &operators[i];
    return nullptr;
}

bool OpenDellReceiver(const DellReceiverTarget& target, ExecutableImage& image, DellReceiverPin& pin)
{
    Vnode* vnode = nullptr;
    VnodeStat entry{};
    char resolved[64]{};
    int error = VfsOpenExecutable(target.path, &vnode, resolved, sizeof(resolved));
    if (!error && !DellReceiverPathMatches(target, resolved)) error = -13;
    // Obtain metadata for the already opened object. FAT's vnode stat omits
    // the regular file mode, and another lookup could select a different file.
    if (!error) {
        VfsPath exact{};
        error = VfsPathFromVnode(vnode, &exact);
        if (!error) {
            error = VfsPathStat(exact, &entry);
            VfsPathRelease(exact);
        }
    }
    if (!error && !DellReceiverMetadataValid(entry.uid, entry.gid, entry.mode, entry.size)) error = -13;
    if (!error) error = ReadExecutableImage(vnode, &image);
    if (vnode) VfsClose(vnode);
    if (error) return false;
    char interpreter[2]{};
    if (image.size != entry.size || !ElfMainInterpreter(image.data, image.size, interpreter, sizeof(interpreter)) ||
        interpreter[0]) return false;
    pin.size = image.size;
    BrookUpdateHash(image.data, image.size, pin.sha);
    return true;
}

int64_t DellUpdateStage(const Process& proc, uint64_t user)
{
    using namespace install_boot;
    using namespace esp_update;
    static_assert(BROOK_DELL_UPDATE_KERNEL_MAX == PairKernelMax);
    static_assert(BROOK_DELL_UPDATE_CAPSULE_MAX == PairInitrdMax);
    static_assert(BROOK_DELL_UPDATE_MANIFEST_BYTES == PairManifestBytes);
    BrookDellUpdateStage request{};
    if (!CopyFromUser(&request, user, sizeof(request))) return -14;
    const auto& manifest = request.manifest;
    uint8_t manifestSha[32];
    BrookUpdateHash(reinterpret_cast<const uint8_t*>(&manifest), sizeof(manifest), manifestSha);
    {
        PolicyLock lock;
        const auto* record = FindDellReceiver(proc);
        if (!DellCurrent(record, proc) || !record->lease.MatchesManifest(manifestSha)) return -13;
    }
    if (request.outcome || request.slot || request.trial_id || request.publisher_status ||
        Nonzero(request.reserved, sizeof(request.reserved)) || !request.kernel || !request.capsule ||
        !ValidateGenericEspManifest({manifest.pair, sizeof(manifest.pair)}, manifest.kernel_bytes,
                                    manifest.capsule_bytes)) return -22;
    const uint64_t pages = (manifest.kernel_bytes + manifest.capsule_bytes + 4095) / 4096;
    const auto memory = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC);
    if (!memory) return -12;
    auto* kernel = reinterpret_cast<uint8_t*>(memory.raw());
    auto* capsule = kernel + manifest.kernel_bytes;
    auto copy = [&](uint8_t* destination, uint64_t source, size_t bytes) {
        if (source > ~uint64_t{0} - bytes) return false;
        for (size_t offset = 0; offset < bytes;) {
            const size_t chunk = bytes - offset < 65536 ? bytes - offset : 65536;
            if (HasPendingSignals() || !DebugBridgeV3HoldsUpdateLease(proc) ||
                !CopyFromUser(destination + offset, source + offset, chunk)) return false;
            offset += chunk;
        }
        return true;
    };
    if (!copy(kernel, request.kernel, manifest.kernel_bytes) ||
        !copy(capsule, request.capsule, manifest.capsule_bytes)) {
        VmmFreePages(memory, pages);
        return -13;
    }
    const PublicationAdmission admission{
        [](void* owner) { return !HasPendingSignals() && DebugBridgeV3HoldsUpdateLease(*static_cast<const Process*>(owner)); },
        [](void* owner) { return !HasPendingSignals() && DebugBridgeV3ConsumeDellUpdateLease(*static_cast<const Process*>(owner)); },
        const_cast<Process*>(&proc),
    };
    const auto result = StageGenericEsp(GenericEspFreeDrive(),
        {{kernel, manifest.kernel_bytes}, {capsule, manifest.capsule_bytes}, {manifest.pair, sizeof(manifest.pair)}},
        admission).publication;
    VmmFreePages(memory, pages);
    request.publisher_status = static_cast<uint8_t>(result.status);
    request.slot = result.slot == Slot::A ? 'A' : result.slot == Slot::B ? 'B' : 0;
    request.trial_id = result.trialId;
    request.outcome = result.status == PublishStatus::Published ? BROOK_DELL_UPDATE_UPDATED :
        result.status == PublishStatus::ConfigUncertain || result.status == PublishStatus::RecoverConfig ||
        result.status == PublishStatus::ConfigUnchanged || result.status == PublishStatus::SlotFailed ||
        result.previousCleared ? BROOK_DELL_UPDATE_NEEDS_INSPECTION : BROOK_DELL_UPDATE_REFUSED;
    DebugJobDellUpdateResult(proc, request.outcome, request.slot, request.trial_id, request.publisher_status);
    return CopyToUser(user, &request, sizeof(request)) ? 0 : -14;
}

int64_t DellReceiverSyscall(const Process& proc, uint64_t operation, uint64_t value,
                            uint64_t user, uint64_t size)
{
    using Phase = DellReceiverLease::Phase;
    if (operation == BROOK_PAIR_RECEIVER_DELL_MANIFEST || operation == BROOK_PAIR_RECEIVER_DELL_STAGE) {
        {
            PolicyLock lock;
            const auto* record = FindDellReceiver(proc);
            if (!DellCurrent(record, proc) || value != record->lease.generation ||
                !record->lease.ProvedUpdate()) return -13;
        }
        if (operation == BROOK_PAIR_RECEIVER_DELL_STAGE)
            return size == sizeof(BrookDellUpdateStage) ? DellUpdateStage(proc, user) : -22;
        BrookDellUpdateManifest manifest{};
        if (size != sizeof(manifest)) return -22;
        if (!CopyFromUser(&manifest, user, sizeof(manifest))) return -14;
        if (!install_boot::esp_update::ValidateGenericEspManifest({manifest.pair, sizeof(manifest.pair)},
                manifest.kernel_bytes, manifest.capsule_bytes)) return -13;
        uint8_t sha[32];
        BrookUpdateHash(reinterpret_cast<const uint8_t*>(&manifest), sizeof(manifest), sha);
        PolicyLock lock;
        auto* record = FindDellReceiver(proc);
        return DellCurrent(record, proc) && value == record->lease.generation &&
               record->lease.RecordManifest(sha) ? 0 : -13;
    }
    if (operation == BROOK_PAIR_RECEIVER_CLAIM && size == sizeof(BrookPairedReceiverLease)) {
        BrookPairedReceiverLease reply{};
        {
            PolicyLock lock;
            auto* record = FindDellReceiver(proc);
            if (!DellCurrent(record, proc) || value != record->lease.protocol ||
                !record->lease.Claim(static_cast<uint8_t>(value))) return -13;
            reply.generation = record->lease.generation;
            reply.protocol = record->lease.protocol;
            reply.suite = BrookBridgeV3OperatorSuite;
            reply.flags = BROOK_PAIR_RECEIVER_TYPED_DELL;
        }
        if (CopyToUser(user, &reply, sizeof(reply))) return 0;
        DebugBridgeV3DellReceiverReexec(proc);
        return -14;
    }
    if (operation == BROOK_PAIR_RECEIVER_CURRENT && !user && !size) {
        PolicyLock lock;
        const auto* record = FindDellReceiver(proc);
        return DellCurrent(record, proc) && value == record->lease.generation &&
               record->lease.phase != Phase::Prepared ? 0 : -13;
    }
    if (operation == BROOK_PAIR_RECEIVER_CHALLENGE && size == sizeof(BrookPairedReceiverChallenge)) {
        BrookPairedReceiverChallenge exchange{};
        BrookBridgeV3ClientHello client{};
        BrookBridgeV3ServerHello server{};
        if (!CopyFromUser(&exchange, user, sizeof(exchange))) return -14;
        if (!BrookBridgeV3DecodeClient(&client, exchange.client) ||
            !Nonzero(exchange.ephemeral, sizeof(exchange.ephemeral))) return -13;
        if (!StrongRandomBytes(server.nonce, sizeof(server.nonce)) ||
            !Nonzero(server.nonce, sizeof(server.nonce))) return -5;
        {
            PolicyLock lock;
            auto* record = FindDellReceiver(proc);
            if (!DellCurrent(record, proc) || value != record->lease.generation ||
                !BrookUpdateEqual(exchange.boot, record->lease.bootId, sizeof(exchange.boot))) return -13;
            const auto* entry = MeasuredDellOperator(record->lease.operatorId);
            if (!entry || !record->lease.RecordChallenge(client)) return -13;
            memcpy(server.boot_id, record->lease.bootId, sizeof(server.boot_id));
            memcpy(server.ephemeral, exchange.ephemeral, sizeof(server.ephemeral));
            memcpy(exchange.operator_key, entry->key, sizeof(exchange.operator_key));
            memset(exchange.server, 0, sizeof(exchange.server));
            BrookBridgeV3EncodeServer(exchange.server, &server);
            memcpy(record->client, exchange.client, sizeof(record->client));
            memcpy(record->server, exchange.server, sizeof(record->server));
        }
        if (CopyToUser(user, &exchange, sizeof(exchange))) return 0;
        DebugBridgeV3DellReceiverReexec(proc);
        return -14;
    }
    if (operation != BROOK_PAIR_RECEIVER_PROVE || size != BrookBridgeV3ProofBytes) return -22;

    uint8_t proof[BrookBridgeV3ProofBytes], client[BrookBridgeV3ClientBytes];
    uint8_t server[BrookBridgeV3ServerBytes], key[32];
    if (!CopyFromUser(proof, user, sizeof(proof))) return -14;
    {
        PolicyLock lock;
        auto* record = FindDellReceiver(proc);
        if (!DellCurrent(record, proc) || value != record->lease.generation) return -13;
        const auto* entry = MeasuredDellOperator(record->lease.operatorId);
        if (!entry || !record->lease.BeginProof()) return -13;
        memcpy(client, record->client, sizeof(client));
        memcpy(server, record->server, sizeof(server));
        memcpy(key, entry->key, sizeof(key));
    }
    const bool verified = BrookBridgeV3Verify(proof, key, client, server);
    PolicyLock lock;
    auto* record = FindDellReceiver(proc);
    if (!DellCurrent(record, proc) || value != record->lease.generation) return -13;
    return record->lease.CompleteProof(verified) ? 0 : -13;
}

}

void DebugBridgeV3CaptureDellReceivers()
{
    if (!pairingBootIdentityReady || recoveryLogOnly || !authAvailable) return;
    uint8_t raw[32];
    uint64_t bytes = 0;
    if (!DebugBridgeV3MeasuredInitrd(raw, bytes)) return;
    constexpr DellReceiverOperation targets[]{DellReceiverOperation::Update, DellReceiverOperation::BulkGet};
    for (auto operation : targets) {
        const auto target = DellReceiverTargetFor(operation);
        ExecutableImage image{};
        DellReceiverPin pin{};
        const bool opened = OpenDellReceiver(target, image, pin);
        FreeExecutableImage(&image);
        if (!opened) {
            KPrintf("dell-update: helper admission failed: %s\n", target.path);
            continue;
        }
        {
            PolicyLock lock;
            if (dellPins[target.pin].size) continue;
            dellPins[target.pin] = pin;
        }
        char digest[65];
        EncodeHex(digest, pin.sha, sizeof(pin.sha));
        KPrintf("dell-update: measured helper %s bytes=%lu sha256=%s\n", target.path, pin.size, digest);
    }
}

Process* DebugBridgeV3PrepareDellReceiver(DellReceiverOperation operation,
    const DellReceiverCommandAdmission& admission, const uint8_t (&transaction)[16],
    const uint8_t (&bulkId)[16], const FdEntry* fds, uint64_t jobTag)
{
    if (!jobTag || !fds || !admission.BoundTo(bootId) || !ShutdownLaunchAllowed()) return nullptr;
    const auto target = DellReceiverTargetFor(operation);
    if (!target.path || !DellReceiverLease::Present(transaction, sizeof(transaction)) ||
        (operation == DellReceiverOperation::BulkGet && !DellReceiverLease::Present(bulkId, sizeof(bulkId))))
        return nullptr;
    DellReceiverPin expected{};
    {
        PolicyLock lock;
        if (admission.generation != commandGeneration || !MeasuredDellOperator(admission.operatorId)) return nullptr;
        expected = dellPins[target.pin];
    }
    if (!expected.size) return nullptr;
    ExecutableImage image{};
    DellReceiverPin opened{};
    Process* child = nullptr;
    if (OpenDellReceiver(target, image, opened) && expected.Matches(opened.sha, opened.size)) {
        char boot[33], tx[33], item[33];
        EncodeHex(boot, bootId, sizeof(bootId));
        EncodeHex(tx, transaction, sizeof(transaction));
        EncodeHex(item, bulkId, sizeof(bulkId));
        const char* bulkMode = operation == DellReceiverOperation::BulkGet ? "get" : "frame";
        const char* argv[]{target.path, boot, tx, bulkMode, item, nullptr};
        const char* env[]{nullptr};
        const int argc = operation == DellReceiverOperation::Update ? 3 :
                         operation == DellReceiverOperation::BulkGet ? 5 : 4;
        child = ProcessCreateDebugExecutable(image, argc, argv, 0, env, fds, 0, 0, jobTag);
    }
    FreeExecutableImage(&image);
    if (!child) return nullptr;
    memcpy(child->exePath, target.path, strlen(target.path) + 1);
    {
        PolicyLock lock;
        if (admission.generation == commandGeneration && MeasuredDellOperator(admission.operatorId))
            for (auto& record : dellReceivers)
                if (record.lease.Prepare(target, DellOwner(*child), true, CurrentSuite(), recoveryLogOnly,
                                         admission.generation, ApicTickCount(), admission.operatorId, bootId, transaction))
                    return child;
    }
    ProcessDiscardUnpublished(child);
    return nullptr;
}

bool DebugBridgeV3HoldsUpdateLease(const Process& proc)
{
    PolicyLock lock;
    const auto* record = FindDellReceiver(proc);
    return DellCurrent(record, proc) && record->lease.HoldsUpdate();
}

bool DebugBridgeV3ConsumeDellUpdateLease(const Process& proc)
{
    PolicyLock lock;
    auto* record = FindDellReceiver(proc);
    return DellCurrent(record, proc) && record->lease.ConsumeUpdate();
}

void DebugBridgeV3DellReceiverReexec(const Process& proc)
{
    if (!proc.debugJobId) return;
    PolicyLock lock;
    if (auto* record = FindDellReceiver(proc)) *record = {};
}

void DebugBridgeV3PairedReceiverExiting(const Process* child)
{
    if (!child || !child->debugJobId) return;
    PolicyLock lock;
    if (auto* lease = FindReceiver(*child)) *lease = {};
    if (auto* record = FindDellReceiver(*child)) *record = {};
}

int64_t sys_brook_debug_pairing_receiver(uint64_t operation, uint64_t value, uint64_t user,
                                         uint64_t size, uint64_t, uint64_t)
{
    const auto* proc = ProcessCurrent();
    if (!proc || proc->euid || proc->userNamespace || !proc->debugJobId || proc->pid != proc->tgid ||
        recoveryLogOnly || !pairingBootIdentityReady) return -13;
    bool dell = false;
    {
        PolicyLock lock;
        dell = FindDellReceiver(*proc) != nullptr;
    }
    if (dell) return DellReceiverSyscall(*proc, operation, value, user, size);
    if (operation == BROOK_PAIR_RECEIVER_CLAIM && size == sizeof(BrookPairedReceiverLease)) {
        if (value > BrookBridgeV3Store || !ReceiverPathAllows(*proc, value)) return -13;
        BrookPairedReceiverLease reply{};
        {
            PolicyLock lock;
            const unsigned suite = CurrentSuite();
            if (!suite || commandGeneration == ~uint64_t{0} || FindReceiver(*proc) ||
                (suite == BrookBridgeV3OperatorSuite &&
                 (value == BrookBridgeV3Update || value == BrookBridgeV3Bulk))) return -13;
            for (auto& lease : receivers) {
                if (lease.incarnation) continue;
                lease = {commandGeneration, proc->incarnation, proc->pid, uint8_t(value), uint8_t(suite)};
                reply.generation = lease.generation;
                reply.protocol = lease.protocol;
                reply.suite = lease.suite;
                break;
            }
        }
        if (!reply.generation) return -16;
        if (CopyToUser(user, &reply, sizeof(reply))) return 0;
        DebugBridgeV3PairedReceiverExiting(proc);
        return -14;
    }
    if (operation == BROOK_PAIR_RECEIVER_CURRENT && !user && !size) {
        PolicyLock lock;
        return CurrentReceiver(FindReceiver(*proc), value) ? 0 : -13;
    }
    if (operation != BROOK_PAIR_RECEIVER_CHALLENGE || size != sizeof(BrookPairedReceiverChallenge)) return -22;

    BrookPairedReceiverChallenge exchange{};
    if (!CopyFromUser(&exchange, user, sizeof(exchange))) return -14;
    BrookBridgeV3ClientHello client{};
    if (!BrookBridgeV3DecodePairedClient(&client, exchange.client) ||
        !BrookUpdateEqual(client.boot_id, bootId, sizeof(bootId)) ||
        !BrookUpdateEqual(exchange.boot, bootId, sizeof(bootId)) ||
        !Nonzero(exchange.nonce, sizeof(exchange.nonce)) ||
        !Nonzero(exchange.ephemeral, sizeof(exchange.ephemeral))) return -13;

    EphemeralKey deviceSeed;
    bool known = false;
    {
        PolicyLock lock;
        const auto* lease = FindReceiver(*proc);
        if (!CurrentReceiver(lease, value) || lease->suite != BrookBridgeV3DeviceIdentitySuite ||
            lease->protocol != client.protocol) return -13;
        for (unsigned i = 0; i < localCount; ++i) {
            if (!BrookUpdateEqual(localOperators[i].id, client.operator_id, sizeof(client.operator_id))) continue;
            memcpy(exchange.operator_key, localOperators[i].key, sizeof(exchange.operator_key));
            memcpy(deviceSeed.bytes, localDeviceSeed, sizeof(deviceSeed.bytes));
            known = true;
            break;
        }
    }
    if (!known) return -13;
    BrookBridgeV3ServerHello hello{};
    memcpy(hello.boot_id, exchange.boot, sizeof(hello.boot_id));
    memcpy(hello.nonce, exchange.nonce, sizeof(hello.nonce));
    memcpy(hello.ephemeral, exchange.ephemeral, sizeof(hello.ephemeral));
    if (!BrookBridgeV3ProveDevice(exchange.server, &hello, exchange.client, deviceSeed.bytes)) return -13;
    {
        PolicyLock lock;
        if (!CurrentReceiver(FindReceiver(*proc), value)) return -13;
    }
    return CopyToUser(user, &exchange, sizeof(exchange)) ? 0 : -14;
}

bool DebugBridgeV3HasMeasuredLegacyPairingPolicy()
{
    return pairingBootIdentityReady && authAvailable;
}

bool DebugBridgeV3ResumeMeasuredLegacyPairingPolicy()
{
    PolicyLock lock;
    if (!DebugBridgeV3HasMeasuredLegacyPairingPolicy() || localOverride) return false;
    missingLocalPolicy = true;
    return true;
}
#endif

void DebugBridgeV3RevokeLocalPairing()
{
    if (!pairingBootIdentityReady) return;
    PolicyLock lock;
    if (localOverride && !localCount && !Nonzero(localDeviceSeed, sizeof(localDeviceSeed))) return;
    localOverride = true;
    localCount = 0;
    crypto_wipe(localOperators, sizeof(localOperators));
    crypto_wipe(localDeviceSeed, sizeof(localDeviceSeed));
    if (commandGeneration != ~uint64_t{0}) ++commandGeneration;
}

bool DebugBridgeV3LocalCommandsDrained()
{
    PolicyLock lock;
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    if (!ReceiversDrained()) return false;
#endif
    return activeCommands == 0;
}

bool DebugBridgeV3PublishLocalPairing(const debug_pairing::StoreState& state)
{
    if (!pairingBootIdentityReady || !debug_pairing::ValidStoreState(state)) return false;
    Operator approved[debug_pairing::StoreOperators]{};
    for (unsigned i = 0; i < state.count; ++i) {
        if (!crypto_eddsa_public_key_is_valid(state.operatorKey[i])) return false;
        memcpy(approved[i].key, state.operatorKey[i], 32);
        BrookBridgeV3OperatorId(approved[i].id, approved[i].key);
    }
    {
        PolicyLock lock;
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
        if (!ReceiversDrained()) return false;
#endif
        if (activeCommands || commandGeneration == ~uint64_t{0}) return false;
        localOverride = true;
        localCount = state.enabled ? state.count : 0;
        memcpy(localOperators, approved, sizeof(localOperators));
        memcpy(localDeviceSeed, state.deviceSeed, sizeof(localDeviceSeed));
        ++commandGeneration;
    }
    if (state.enabled && state.count) PublishPanicBootIdentity();
    return true;
}

uint32_t DebugBridgeV3AppendBootIdentity(uint8_t* out, uint32_t capacity)
{
    return panicIdentity.Append(out, capacity);
}

void DebugBridgeV3Initialize(const BootInstallPolicy* policy)
{
    const bool valid = policy && BootInstallPolicyValid(*policy);
    InitializeGeneric(valid ? policy->operatorKeys : nullptr, valid ? policy->operatorCount : 0, false);
}

void DebugBridgeV3InitializeRecovery(const BootInstallRecoveryLog* policy)
{
    const bool valid = policy && BootInstallRecoveryLogValid(*policy);
    InitializeGeneric(valid ? policy->operatorKeys : nullptr, valid ? policy->operatorCount : 0, true);
}
#endif

void DebugBridgeV3LogBoot()
{
    char epoch[33];
    EncodeHex(epoch, bootId, sizeof(bootId));
    KPrintf("BRIDGE_V3_LOCAL build=%s boot_id=%s operators=%u ready=%u\n",
            BuildGitHash(), epoch, OperatorCount, authAvailable ? 1u : 0u);
    KPrintf("BRIDGE_V3_LOCAL policy_sha256=%s\n", policySha[0] ? policySha : "unavailable");
    KPrintf("BRIDGE_V3_LOCAL initrd_sha256=%s\n", initrdSha[0] ? initrdSha : "unavailable");
}

void DebugBridgeV3MeasureInitrd(const uint8_t* bytes, uint64_t length)
{
#if defined(BROOK_GENERIC_INSTALL)
    if (!bytes || !length || __atomic_load_n(&measuredInitrdBytes, __ATOMIC_ACQUIRE)) return;
    BrookUpdateHash(bytes, length, measuredInitrdSha);
    EncodeHex(initrdSha, measuredInitrdSha, sizeof(measuredInitrdSha));
    __atomic_store_n(&measuredInitrdBytes, length, __ATOMIC_RELEASE);
#else
    if (bytes && length) HashHex(initrdSha, bytes, length);
#endif
}

#if defined(BROOK_GENERIC_INSTALL)
bool DebugBridgeV3MeasuredInitrd(uint8_t (&sha)[32], uint64_t& bytes)
{
    bytes = __atomic_load_n(&measuredInitrdBytes, __ATOMIC_ACQUIRE);
    if (!bytes) return false;
    __builtin_memcpy(sha, measuredInitrdSha, sizeof(sha));
    return true;
}
#endif

unsigned DebugBridgeV3OperatorKeyCount()
{
#if defined(BROOK_GENERIC_INSTALL)
    PolicyLock lock;
    if (localOverride) return localCount;
#endif
    return OperatorCount;
}

unsigned DebugBridgeV3ActiveSuite()
{
#if defined(BROOK_GENERIC_INSTALL)
    PolicyLock lock;
    return CurrentSuite();
#else
    return BrookBridgeV3OperatorSuite;
#endif
}

bool DebugBridgeV3Available()
{
#if defined(BROOK_GENERIC_INSTALL)
    return DebugBridgeV3ActiveSuite() != 0;
#else
    return authAvailable;
#endif
}
const char* DebugBridgeV3PolicySha256()
{
#if defined(BROOK_GENERIC_INSTALL)
    PolicyLock lock;
    if (localOverride) return ""; // The measured boot allowlist no longer supplies authorization.
#endif
    return policySha;
}
const char* DebugBridgeV3InitrdSha256() { return initrdSha; }

#if defined(BROOK_GENERIC_INSTALL)
void DebugTcpStart();

void DebugTcpSpawn()
{
    if (DebugBridgeV3Available()) DebugTcpStart();
}
#endif

#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
namespace {

bool DellAdmissionCurrent(void* opaque)
{
    const auto& admission = *static_cast<const DellReceiverCommandAdmission*>(opaque);
    if (!admission.BoundTo(bootId)) return false;
    PolicyLock lock;
    return admission.generation == commandGeneration && MeasuredDellOperator(admission.operatorId);
}

const char* DellSlotName(install_boot::Slot slot, const char* unknown = "none")
{
    using install_boot::Slot;
    return slot == Slot::A ? "A" : slot == Slot::B ? "B" : unknown;
}

bool ReplyDellCommand(Session& session, const char* raw, uint32_t length,
                      const BrookBridgeV3ClientHello& authenticated, const CommandGrant& grant)
{
    using namespace install_boot;
    using namespace esp_update;
    char epoch[33];
    EncodeHex(epoch, bootId, sizeof(bootId));
    const auto request = ParseDellUpdateCommand(raw, length, authenticated.operation, epoch);
    if (request.command == DellUpdateCommand::Other) return false;
    DellReceiverCommandAdmission admission{grant.generation, authenticated.operation, {}, {}};
    memcpy(admission.boot, authenticated.boot_id, sizeof(admission.boot));
    memcpy(admission.operatorId, authenticated.operator_id, sizeof(admission.operatorId));
    const auto reply = [&](const char* text) { session.Append(text, static_cast<uint32_t>(strlen(text))); };
    const auto marker = [&](const char* text) {
        reply(text);
        session.Append(raw + 1, request.tokenBytes);
        reply("\n");
    };
    const auto number = [&](uint64_t value) {
        char text[20];
        unsigned pos = sizeof(text);
        do { text[--pos] = char('0' + value % 10); value /= 10; } while (value);
        session.Append(text + pos, sizeof(text) - pos);
    };
    const auto digest = [&](const uint8_t (&sha)[32]) {
        char text[65]{};
        if (GuardSlotHasDigest(sha)) EncodeHex(text, sha, sizeof(sha));
        reply(text);
    };
    marker("BRIDGE_BEGIN ");
    if (request.command == DellUpdateCommand::Refuse || !DellAdmissionCurrent(&admission) ||
        (request.operation == DellReceiverOperation::Update && !GenericEspPublicationConfigured())) {
        reply("{\"state\":\"refused\"}\n");
    } else if (request.command == DellUpdateCommand::Start) {
        if (DebugChannelSetReplyWriter(WriteEncryptedReply, &session, true)) {
            DebugJobStartDellReceiver(request.job, request.operation, admission, request.transaction, request.bulkId);
            DebugChannelClearReplyWriter();
        } else reply("{\"state\":\"refused\"}\n");
    } else if (request.command == DellUpdateCommand::Status) {
        const auto status = ReadGenericEspStatus(GenericEspFreeDrive());
        reply("{\"state\":\"status\",\"config_readable\":"); number(status.readable);
        reply(",\"running\":\""); reply(DellSlotName(status.running, "unknown"));
        reply("\",\"confirmed\":\""); reply(DellSlotName(status.slots.confirmed));
        reply("\",\"previous\":\""); reply(DellSlotName(status.slots.previous));
        reply("\",\"trial\":\""); reply(DellSlotName(status.slots.trial));
        reply("\",\"trial_id\":"); number(status.slots.trialId);
        reply(",\"slot_a\":\""); reply(GuardSlotHasDigest(status.slotAManifest) ? "valid" : "unknown");
        reply("\",\"slot_b\":\""); reply(GuardSlotHasDigest(status.slotBManifest) ? "valid" : "unknown");
        reply("\",\"slot_a_manifest\":\""); digest(status.slotAManifest);
        reply("\",\"slot_b_manifest\":\""); digest(status.slotBManifest);
        reply("\"}\n");
    } else {
        const auto result = ConfirmGenericEsp(GenericEspFreeDrive(), request.confirm,
            {DellAdmissionCurrent, DellAdmissionCurrent, &admission}).publication;
        const char* outcome = result.status == PublishStatus::Published ? "confirmed" :
            result.status == PublishStatus::AlreadyConfirmed ? "already_confirmed" :
            result.status == PublishStatus::ConfigUncertain || result.status == PublishStatus::RecoverConfig
            ? "needs_inspection" : "refused";
        reply("{\"state\":\""); reply(outcome);
        reply("\",\"slot\":\""); reply(DellSlotName(result.slot));
        reply("\",\"trial_id\":"); number(result.trialId);
        reply("}\n");
    }
    marker("BRIDGE_END ");
    if (session.Flush()) session.Send(BrookBridgeV3End, 0, session.replyDeadline);
    return true;
}

} // namespace
#endif

void DebugBridgeV3Serve(int socket, uint32_t peerAddress, bool local, uint64_t helloDeadline, bool readOnly)
{
#if defined(BROOK_GENERIC_INSTALL)
    // The read-only listener is RTX/legacy only (DebugTcpStart never starts it).
    if (!DebugBridgeV3Available() || local || readOnly) return;
#endif
    uint8_t client[BrookBridgeV3ClientBytes];
    if (!ReadExact(socket, client, 1, helloDeadline)) return;
    if (client[0] != ClientMagic[0]) {
#if !defined(BROOK_GENERIC_INSTALL)
        if (client[0] == '@' || client[0] == 'b')
            ServePublicCaps(socket, static_cast<char>(client[0]), local, helloDeadline);
#endif
        return;
    }
    constexpr uint32_t magicBytes = sizeof(ClientMagic) - 1;
    if (local || !ReadExact(socket, client + 1, magicBytes - 1, helloDeadline) ||
        memcmp(client, ClientMagic, magicBytes) ||
        !ReadExact(socket, client + magicBytes, sizeof(client) - magicBytes, helloDeadline)) return;

    Session session(socket);
    BrookBridgeV3ClientHello request{};
    CommandGrant grant;
    if (!Authenticate(session, client, request, grant, helloDeadline) || !grant.IsCurrent() ||
        !session.Send(BrookBridgeV3Ready, 0, helloDeadline)) return;

    const uint64_t requestDeadline = ApicTickCount() + RequestTimeoutMs;
    char command[DebugBridgeV3CommandBytes];
    uint32_t length = 0, endLength = 0;
    if (!session.Read(BrookBridgeV3Data, command, sizeof(command), length, requestDeadline) ||
        !DebugBridgeV3CommandAllowed(command, length, request.operation) ||
        !session.Read(BrookBridgeV3End, nullptr, 0, endLength, requestDeadline) ||
        !grant.Dispatch()) return;
#if defined(BROOK_GENERIC_INSTALL)
    if (recoveryLogOnly) {
        char epoch[33];
        EncodeHex(epoch, bootId, sizeof(bootId));
        const auto logRequest = DebugBridgeV3RecoveryLogRequest(command, length, request.operation, epoch);
        if (logRequest.op != RecoveryLogOp::Deny) ReplyRecoveryLog(session, logRequest, command + 1, epoch);
        return;
    }
#endif
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    if (ReplyDellCommand(session, command, length, request, grant)) {
        crypto_wipe(command, sizeof(command));
        return;
    }
#endif
    command[--length] = '\0';

    if (!DebugChannelSetReplyWriter(WriteEncryptedReply, &session, true)) return;
    if (request.operation == 1) DebugPresenceRequestBegin(peerAddress);
    DebugHandleCommand(command, length);
    DebugChannelClearReplyWriter();
    if (request.operation == 1) DebugPresenceRequestEnd();
    if (session.Flush()) session.Send(BrookBridgeV3End, 0, session.replyDeadline);
    crypto_wipe(command, sizeof(command));
}

}

namespace brook {
// Generic sessions report the policy suite (Dell line behaviour).
unsigned DebugBridgeV3ReplySuite() { return DebugBridgeV3ActiveSuite(); }
}
#endif // BROOK_GENERIC_INSTALL
