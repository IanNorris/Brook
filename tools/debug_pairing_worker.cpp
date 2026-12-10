#include "brook_debug_pairing_worker.h"
#include "debug_pairing_controller.h"
#include "debug_pairing_store.h"
#include "rtx_pairing_recovery.h"
#include "debug_pairing_transport.h"
#include "base45.h"
#include "debug_pairing_words.inc"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/mem.h>
#include <openssl/rand.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace brook::debug_pairing {
namespace {

constexpr unsigned CommandBridgePort = 1234;
constexpr uint64_t DrainLimitMs = 22000;
enum Health : uint8_t {
    Healthy = BROOK_PAIR_HEALTHY, NoAddress = BROOK_PAIR_NO_ADDRESS,
    NoEntropyOrStore = BROOK_PAIR_STATE_ERROR, PortBusy = BROOK_PAIR_PORT_BUSY,
    NoBridgePolicy = BROOK_PAIR_BRIDGE_ERROR,
};

enum DisplayState : uint8_t { Unavailable, Off, Ready, CodeVisible, Enrolling, Paired };

#if defined(BROOK_PAIRING_WORKER_HOST_PEER)
} // namespace
// Host interop peer only: the kernel interface is emulated in-process, the
// store belongs to the test user and the listener is mapped to loopback.
int HostPairingWorkerCall(unsigned operation, void* data, size_t length);
void HostPairingListenAddress(int socket, sockaddr_in& address);
namespace {
int PrivateCall(unsigned operation, void* data = nullptr, size_t length = 0)
{
    return HostPairingWorkerCall(operation, data, length);
}
uid_t StoreOwner() { return getuid(); }
gid_t StoreGroup() { return getgid(); }
#else
int PrivateCall(unsigned operation, void* data = nullptr, size_t length = 0)
{
    return int(syscall(BROOK_SYS_DEBUG_PAIRING_WORKER, operation, data, length, 0, 0, 0));
}
constexpr uid_t StoreOwner() { return 0; }
constexpr gid_t StoreGroup() { return 0; }
#endif
static_assert(sizeof(BrookPairingWorkerPolicy::state) == StoreStateBytes);

uint64_t Now(void*)
{
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return MaxMonotonicValue;
    return uint64_t(time.tv_sec) * 1000 + uint64_t(time.tv_nsec) / 1000000;
}

void FillHex(char* out, const uint8_t* bytes, size_t size)
{
    constexpr char Hex[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        out[i * 2] = Hex[bytes[i] >> 4];
        out[i * 2 + 1] = Hex[bytes[i] & 15];
    }
    out[size * 2] = '\0';
}

bool WordList(char (&out)[97], const uint8_t (&code)[wire::CodeBytes])
{
    uint16_t words[wire::WordCount];
    if (!wire::DecodeWords(words, code)) return false;
    size_t at = 0;
    for (const auto index : words) {
        const char* word = PairingWords[index];
        const size_t length = std::strlen(word);
        if (at + length + 2 > sizeof(out)) return false;
        if (at) out[at++] = ' ';
        std::memcpy(out + at, word, length);
        at += length;
    }
    out[at] = '\0';
    OPENSSL_cleanse(words, sizeof(words));
    return true;
}

bool BuildCodeView(BrookPairingWorkerStatus& status, const PairingEndpoint& endpoint,
                   const uint8_t (&tag)[32], const uint8_t (&code)[wire::CodeBytes])
{
    uint8_t packet[wire::QrBytes]{1, endpoint.kind};
    std::memcpy(packet + 2, endpoint.address, sizeof(endpoint.address));
    std::memcpy(packet + 6, endpoint.bridgePort, sizeof(endpoint.bridgePort));
    std::memcpy(packet + 8, endpoint.boot, sizeof(endpoint.boot));
    std::memcpy(packet + 24, tag, sizeof(tag));
    std::memcpy(packet + 56, code, sizeof(code));
    constexpr size_t prefixSize = sizeof(wire::QrPrefix) - 1;
    std::memcpy(status.qr, wire::QrPrefix, prefixSize);
    const bool encoded = wire::ValidQr(packet, sizeof(packet)) &&
        Base45Encode(status.qr + prefixSize, sizeof(status.qr) - prefixSize, packet, sizeof(packet)) > 0;
    OPENSSL_cleanse(packet, sizeof(packet));
    if (!encoded || !WordList(status.words, code)) return false;
    FillHex(status.device_fingerprint, tag, sizeof(tag));
    std::snprintf(status.address, sizeof(status.address), "%u.%u.%u.%u:%u",
                  endpoint.address[0], endpoint.address[1], endpoint.address[2], endpoint.address[3],
                  CommandBridgePort);
    return true;
}

class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd_(fd) {}
    ~Descriptor() { Reset(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int Get() const { return fd_; }
    void Reset(int next = -1)
    {
        if (fd_ >= 0) close(fd_);
        fd_ = next;
    }

private:
    int fd_;
};

bool ReadWorkerInfo(BrookPairingWorkerInfo& info)
{
    return PrivateCall(BROOK_PAIRING_WORKER_INFO, &info, sizeof(info)) == 0 &&
        info.version == BROOK_PAIRING_WORKER_VERSION && info.machine_kind == BROOK_PAIRING_WORKER_RTX &&
        info.purpose <= BROOK_PAIR_PURPOSE_DISABLE && info.retention <= BROOK_PAIR_RETENTION_PERSISTENT &&
        !wire::Nonzero(info.reserved, sizeof(info.reserved)) && !info.padding &&
        wire::Nonzero(info.boot, sizeof(info.boot));
}

// Publishes paired Command under the kernel's boot-scoped owner. The kernel
// recomputes the record's fingerprints and checks them against what was
// shown (enrollment) or locally confirmed (restore).
bool PublishPolicy(const StoreState& record, uint8_t kind, const BrookPairingWorkerGrant& grant,
                   uint64_t recoveryGeneration, const uint8_t (&boot)[16])
{
    BrookPairingWorkerPolicy policy{};
    policy.grant = grant;
    policy.recovery_generation = recoveryGeneration;
    std::memcpy(policy.boot, boot, sizeof(boot));
    policy.kind = kind;
    uint8_t bytes[StoreStateBytes]{};
    const bool published = EncodeStoreState(bytes, record) &&
        (std::memcpy(policy.state, bytes, sizeof(bytes)), true) &&
        PrivateCall(BROOK_PAIRING_WORKER_POLICY, &policy, sizeof(policy)) == 0;
    OPENSSL_cleanse(bytes, sizeof(bytes));
    OPENSSL_cleanse(&policy, sizeof(policy));
    return published;
}

// Revokes paired Command and waits for in-flight paired commands to drain.
bool RevokeKernelPolicy()
{
    const uint64_t began = Now(nullptr);
    if (began == MaxMonotonicValue) return false;
    while (Now(nullptr) - began < DrainLimitMs) {
        const int result = PrivateCall(BROOK_PAIRING_WORKER_REVOKE);
        if (result == 0) return true;
        if (result >= 0 || errno != EAGAIN) return false;
        poll(nullptr, 0, 50);
    }
    return false;
}

// Local disable: Command is off first, then the record becomes a tombstone.
bool DisableStore(int root)
{
    if (!RevokeKernelPolicy()) return false;
    Descriptor directory(OpenPairingStore(root, false, StoreOwner(), StoreGroup()));
    if (directory.Get() == -ENOENT) return true;
    return directory.Get() >= 0 && RevokeRtxRecovery(directory.Get(), StoreOwner(), StoreGroup()) == 0;
}

struct KernelBackend {
    int root = -1;
    Health health = Healthy;
    uint64_t prompt = 0, guarded = 0, deadline = 0;
    uint8_t boot[16]{};
    RtxPairingRetention retention = RtxPairingRetention::Session;
    BrookPairingWorkerGrant admitted{}, releasing{};

    static bool Random(uint8_t* bytes, size_t size, void*) { return RAND_bytes(bytes, size) == 1; }

    static bool Gate(PairingController::CandidateGate action,uint64_t code,void* data)
    {
        auto& backend=*static_cast<KernelBackend*>(data);
        if(action==PairingController::CandidateGate::Cancel) {
            if(!backend.admitted.guarded_generation || backend.admitted.code_generation!=code) return false;
            BrookPairingWorkerEnrollment result{backend.admitted,0,{}};
            backend.admitted={};
            (void)PrivateCall(BROOK_PAIRING_WORKER_ENROLL_END,&result,sizeof(result));
            return false;
        }
        BrookPairingWorkerGrant grant{backend.prompt,backend.guarded,code};
        if (!grant.guarded_generation || !grant.code_generation || backend.admitted.guarded_generation)
            return false;
        const bool enroll=action==PairingController::CandidateGate::Enroll;
        if (PrivateCall(enroll?BROOK_PAIRING_WORKER_ENROLL_BEGIN:BROOK_PAIRING_WORKER_CODE_ACTIVE,
                        &grant,sizeof(grant)) != 0) return false;
        if (enroll) backend.admitted=grant;
        return true;
    }

    static bool Store(const StoreState& record, void* data)
    {
        auto& backend = *static_cast<KernelBackend*>(data);
        // A pending record has no boot authority. Only persistent enrollment
        // commits a record for the next boot, after this boot published it.
        if (!backend.admitted.guarded_generation) return false;
        BrookPairingWorkerEnrollment result{};
        result.grant=backend.admitted;
        backend.admitted={};
        Descriptor directory(OpenPairingStore(backend.root, true, StoreOwner(), StoreGroup()));
        result.persisted=directory.Get()>=0 &&
            WriteRtxPending(directory.Get(),record,StoreOwner(),StoreGroup(),backend.retention)==0;
        const bool acknowledged=PrivateCall(BROOK_PAIRING_WORKER_ENROLL_END,&result,sizeof(result))==0;
        if (!result.persisted || !acknowledged)
            backend.health=result.persisted?NoBridgePolicy:NoEntropyOrStore;
        if (result.persisted && acknowledged) backend.releasing=result.grant;
        // Publish before S2, so MC's first permitted Command sees the policy.
        const bool published=result.persisted && acknowledged &&
            PublishPolicy(record,BROOK_PAIR_POLICY_ENROLLED,result.grant,0,backend.boot);
        if (!published) {
            if (result.persisted && acknowledged) backend.health=NoBridgePolicy;
            return false;
        }
        if (backend.retention != RtxPairingRetention::Persistent) return true;
        RtxPendingIdentity identity{};
        StoreState committed{};
        const bool commit = ReadRtxRecovery(directory.Get(),identity,StoreOwner(),StoreGroup()) ==
                RtxRecoveryState::Dormant && identity.retention==backend.retention &&
            ConfirmRtxRecovery(directory.Get(),identity,committed,StoreOwner(),StoreGroup()) ==
                RtxRecoveryResult::Committed;
        OPENSSL_cleanse(&committed,sizeof(committed));
        if (commit) return true;
        // An incomplete enrollment does not receive S2. End Command even
        // when the store cannot durably record the rollback.
        (void)DisableStore(backend.root);
        backend.health=NoEntropyOrStore;
        return false;
    }

    static bool Fence(void*)
    {
        const uint64_t began = Now(nullptr);
        if (began == MaxMonotonicValue) return false;
        while (Now(nullptr) - began < DrainLimitMs) {
            const int result = PrivateCall(BROOK_PAIRING_WORKER_FENCE);
            if (result == 0) return true;
            if (result >= 0 || errno != EAGAIN) return false;
            poll(nullptr, 0, 50);
        }
        return false;
    }
};

int Receive(uint8_t* out, size_t length, void* socket)
{
    const ssize_t count = recv(*static_cast<const int*>(socket), out, length, MSG_DONTWAIT);
    if (count > 0) return int(count);
    return count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

int Send(const uint8_t* bytes, size_t length, void* socket)
{
    const ssize_t count = send(*static_cast<const int*>(socket), bytes, length, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (count > 0) return int(count);
    return count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

class Worker {
public:
    Worker(KernelBackend& backend, PolicyRead read, const StoreState& record)
        : backend_(backend), controller_({Now, KernelBackend::Random, KernelBackend::Store,
                                         KernelBackend::Fence, &backend, KernelBackend::Gate},
                                         backend.root >= 0, read, false, record) {}

    int Run();

private:
    bool RefreshEndpoint();
    bool Publish();
    bool Apply();
    Health OpenListener();
    void ClosePeer();
    void DropListener();

    KernelBackend& backend_;
    PairingController controller_;
    PairingEndpoint endpoint_{};
    Descriptor listener_;
    int accepted_ = -1;
    std::optional<PairingTransport> transport_;
    BrookPairingWorkerRequest request_{};
    size_t actionBytes_ = 0;
    bool disabled_ = false;

public:
    bool Disabled() const { return disabled_; }
};

bool Worker::RefreshEndpoint()
{
    BrookPairingWorkerInfo info{};
    if (!ReadWorkerInfo(info)) return false;
    endpoint_.kind = info.machine_kind;
    std::memcpy(endpoint_.boot, info.boot, sizeof(info.boot));
    std::memcpy(backend_.boot, info.boot, sizeof(info.boot));
    std::memcpy(endpoint_.address, info.address, sizeof(info.address));
    std::memcpy(endpoint_.bridgePort, info.bridge_port, sizeof(info.bridge_port));
    backend_.prompt=info.prompt_generation;
    backend_.guarded=info.guarded_generation;
    backend_.deadline=info.deadline;
    backend_.retention=info.retention==BROOK_PAIR_RETENTION_PERSISTENT ?
        RtxPairingRetention::Persistent : RtxPairingRetention::Session;
    return controller_.SetEndpoint(endpoint_);
}

bool Worker::Publish()
{
    uint8_t code[wire::CodeBytes]{}, device[32]{};
    BrookPairingWorkerStatus status{};
    status.version = BROOK_PAIRING_WORKER_VERSION;
    status.generation = controller_.Generation();
    status.operator_count = controller_.OperatorCount();
    status.state = !controller_.Available() ? Unavailable :
        (status.operator_count ? Paired : (controller_.Enabled() ? Ready : Off));
    status.error = backend_.health;
    (void)controller_.Fingerprints(device, status.operator_fingerprints);
    if (!status.error && listener_.Get() >= 0 && controller_.ReadLocalCode(code, status.expires)) {
        status.state = CodeVisible;
        status.code_generation = controller_.CodeGeneration();
        if (status.expires>backend_.deadline) status.expires=backend_.deadline;
        if (!BuildCodeView(status, endpoint_, device, code)) {
            OPENSSL_cleanse(code, sizeof(code));
            OPENSSL_cleanse(&status, sizeof(status));
            return false;
        }
    }
    OPENSSL_cleanse(code, sizeof(code));
    const bool published = PrivateCall(BROOK_PAIRING_WORKER_STATUS, &status, sizeof(status)) == 0;
    OPENSSL_cleanse(&status, sizeof(status));
    return published;
}

void Worker::ClosePeer()
{
    transport_.reset();
    if (accepted_ >= 0) close(accepted_);
    accepted_ = -1;
    if (backend_.releasing.guarded_generation) {
        (void)PrivateCall(BROOK_PAIRING_WORKER_ENROLL_RELEASE,&backend_.releasing,
                          sizeof(backend_.releasing));
        backend_.releasing={};
    }
}

void Worker::DropListener()
{
    ClosePeer();
    listener_.Reset();
}

Health Worker::OpenListener()
{
    listener_.Reset(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (listener_.Get() < 0) return NoBridgePolicy;
    // A previous worker's accepted connection may still be in TIME_WAIT on
    // this port (Brook and Linux both refuse the bind without this); a live
    // listener still conflicts, so this never lets two workers listen.
    const int reuse = 1;
    if (setsockopt(listener_.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse))) {
        listener_.Reset();
        return NoBridgePolicy;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(CommandBridgePort + wire::PairingPortOffset);
    std::memcpy(&address.sin_addr, endpoint_.address, sizeof(address.sin_addr));
#if defined(BROOK_PAIRING_WORKER_HOST_PEER)
    HostPairingListenAddress(listener_.Get(), address);
#endif
    if (bind(listener_.Get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
        listen(listener_.Get(), 1) == 0) return Healthy;
    const Health failure = errno == EADDRINUSE ? PortBusy : NoBridgePolicy;
    listener_.Reset();
    return failure;
}

bool Worker::Apply()
{
    auto* bytes = reinterpret_cast<uint8_t*>(&request_);
    const ssize_t got = read(0, bytes + actionBytes_, sizeof(request_) - actionBytes_);
    if (got <= 0) return got < 0 && errno == EINTR;
    actionBytes_ += size_t(got);
    if (actionBytes_ < sizeof(request_)) return true;
    actionBytes_ = 0;
    using Action = PairingController::Action;
    if (request_.action > BROOK_PAIR_RESTORE ||
        wire::Nonzero(request_.reserved, sizeof(request_.reserved))) return false;
    if (request_.action == BROOK_PAIR_RESTORE) return true; // nothing dormant here
    if (request_.action == BROOK_PAIR_DISABLE || request_.action == BROOK_PAIR_REMOVE) {
        // Paired Command only: removing the operator is disabling pairing.
        DropListener();
        (void)controller_.ApplyLocal(Action::Dismiss, controller_.Generation());
        disabled_ = DisableStore(backend_.root);
        backend_.health = disabled_ ? Healthy : NoEntropyOrStore;
        return false;
    }
    constexpr Action actions[]{Action::ShowCode, Action::NewCode, Action::Dismiss, Action::Disable, Action::Remove};
    const Action action = actions[request_.action];
    const bool opening = action == Action::ShowCode || action == Action::NewCode;
    backend_.health = Healthy;
    const uint64_t generation = request_.generation ? request_.generation : controller_.Generation();
    DropListener();
    if (opening && (!RefreshEndpoint() || !backend_.prompt || !backend_.guarded || Now(nullptr)>=backend_.deadline))
        backend_.health = NoAddress;
    if (!backend_.health && !controller_.ApplyLocal(action, generation, request_.index))
        backend_.health = NoEntropyOrStore;
    if (opening && !backend_.health) {
        backend_.health = OpenListener();
        if (backend_.health) (void)controller_.ApplyLocal(Action::Dismiss, controller_.Generation());
    }
    return Publish();
}

int Worker::Run()
{
    if (!Publish()) return 1;
    for (;;) {
        const bool serving = listener_.Get() >= 0 || accepted_ >= 0;
        pollfd events[]{
            {0, POLLIN, 0},
            {accepted_ < 0 ? listener_.Get() : -1, POLLIN, 0},
            {accepted_, short(transport_ && transport_->WantsWrite() ? POLLOUT : POLLIN), 0},
        };
        const int ready = poll(events, 3, serving ? 250 : -1);
        if (ready < 0) { if (errno == EINTR) continue; return 1; }
        if (events[0].revents) {
            if (Apply()) continue;
            if (!disabled_) return 1;
            // Report Off with no operators, then leave: nothing is paired.
            BrookPairingWorkerStatus off{};
            off.version = BROOK_PAIRING_WORKER_VERSION;
            off.generation = controller_.Generation() + 1;
            off.state = Off;
            (void)PrivateCall(BROOK_PAIRING_WORKER_STATUS, &off, sizeof(off));
            return 0;
        }

        const auto previous = endpoint_;
        if (listener_.Get() >= 0 &&
            (!RefreshEndpoint() || !backend_.guarded || Now(nullptr)>=backend_.deadline ||
             std::memcmp(previous.address, endpoint_.address, sizeof(endpoint_.address)))) {
            DropListener();
            (void)controller_.ApplyLocal(PairingController::Action::Dismiss, controller_.Generation());
            if (!Publish()) return 1;
            continue;
        }

        if (events[1].revents & POLLIN) {
            accepted_ = accept4(listener_.Get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (accepted_ >= 0) transport_.emplace(controller_, Now, nullptr, Receive, Send, &accepted_);
        }

        if (transport_) {
            const auto state = transport_->Step();
            if (state != PairingTransport::Status::Waiting) ClosePeer();
        }

        uint8_t code[wire::CodeBytes]{};
        uint64_t expires = 0;
        const bool hasCode = listener_.Get() >= 0 && controller_.ReadLocalCode(code, expires);
        OPENSSL_cleanse(code, sizeof(code));
        if (listener_.Get() >= 0 && !hasCode) {
            listener_.Reset();
            if (!Publish()) return 1;
        }
    }
}

// Started over an existing dormant record: report its identity, open no
// listener and emit no code. Only a kernel-delivered RESTORE (after a local
// Confirm of exactly this identity) or DISABLE changes anything.
class RecoveryWorker {
public:
    RecoveryWorker(int root, const RtxPendingIdentity& identity) : root_(root), identity_(identity) {}

    int Run()
    {
        BrookPairingWorkerInfo info{};
        if (!ReadWorkerInfo(info)) return 1;
        std::memcpy(boot_, info.boot, sizeof(boot_));
        BrookPairingWorkerRecovery report{};
        report.generation = identity_.generation;
        report.count = identity_.count;
        report.retention = static_cast<uint8_t>(identity_.retention);
        std::memcpy(report.device, identity_.device, sizeof(report.device));
        std::memcpy(report.operators, identity_.operators, sizeof(report.operators));
        std::memcpy(report.digest, identity_.digest, sizeof(report.digest));
        if (PrivateCall(BROOK_PAIRING_WORKER_RECOVERY, &report, sizeof(report)) != 0)
            return 1;
        if (info.purpose==BROOK_PAIR_PURPOSE_BOOT) {
            Restore(true);
            return paired_ ? 0 : 1;
        }
        if (!Publish(false)) return 1;
        for (;;) {
            BrookPairingWorkerRequest request{};
            size_t got = 0;
            while (got < sizeof(request)) {
                // Wait in poll(): the kernel's action writes wake poll
                // subscribers, not a reader blocked in read().
                pollfd input{0, POLLIN, 0};
                if (poll(&input, 1, -1) < 0) {
                    if (errno == EINTR) continue;
                    return 1;
                }
                const ssize_t count = read(0, reinterpret_cast<uint8_t*>(&request) + got, sizeof(request) - got);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) return 0; // the kernel closed the action pipe
                got += size_t(count);
            }
            if (wire::Nonzero(request.reserved, sizeof(request.reserved))) return 1;
            if (request.action == BROOK_PAIR_DISABLE || request.action == BROOK_PAIR_REMOVE) {
                const bool disabled = DisableStore(root_);
                (void)Publish(false, true);
                return disabled ? 0 : 1;
            }
            if (request.action != BROOK_PAIR_RESTORE || paired_ ||
                request.generation != identity_.generation) continue;
            Restore();
        }
    }

private:
    void Restore(bool automatic = false)
    {
        Descriptor directory(OpenPairingStore(root_, false, StoreOwner(), StoreGroup()));
        StoreState record{};
        const bool loaded = directory.Get() >= 0 && (automatic ?
            ReadRtxPersistent(directory.Get(), identity_, record, StoreOwner(), StoreGroup()) :
            ConfirmRtxRecovery(directory.Get(), identity_, record, StoreOwner(), StoreGroup()) ==
                RtxRecoveryResult::ConfirmedDormant);
        // The kernel requires the same device and operator fingerprints when
        // publishing. MC continues to require its existing device route pin.
        paired_ = loaded && PublishPolicy(record, BROOK_PAIR_POLICY_RESTORED, {}, identity_.generation, boot_);
        OPENSSL_cleanse(&record, sizeof(record));
        health_ = paired_ ? Healthy : (loaded ? NoBridgePolicy : NoEntropyOrStore);
        (void)Publish(paired_);
    }

    bool Publish(bool paired, bool off = false)
    {
        BrookPairingWorkerStatus status{};
        status.version = BROOK_PAIRING_WORKER_VERSION;
        status.generation = ++generation_;
        status.state = paired ? Paired : Off;
        status.error = off ? Healthy : health_;
        if (paired) {
            status.operator_count = identity_.count;
            std::memcpy(status.operator_fingerprints, identity_.operators, sizeof(status.operator_fingerprints));
        }
        return PrivateCall(BROOK_PAIRING_WORKER_STATUS, &status, sizeof(status)) == 0;
    }

    int root_;
    RtxPendingIdentity identity_;
    uint8_t boot_[16]{};
    uint64_t generation_ = 0;
    Health health_ = Healthy;
    bool paired_ = false;
};

} // namespace

int WorkerMain()
{
    BrookPairingWorkerInfo info{};
    if (!ReadWorkerInfo(info)) return 1;
    Descriptor root(BROOK_PAIRING_WORKER_ROOT_FD);
    struct stat backing{};
    if (fstat(root.Get(), &backing) || !S_ISDIR(backing.st_mode)) return 1;
    if (info.purpose==BROOK_PAIR_PURPOSE_DISABLE) {
        const bool disabled=DisableStore(root.Get());
        BrookPairingWorkerStatus status{};
        status.version=BROOK_PAIRING_WORKER_VERSION;
        status.state=Off;
        status.generation=1;
        status.error=disabled?Healthy:NoEntropyOrStore;
        const bool reported=PrivateCall(BROOK_PAIRING_WORKER_STATUS,&status,sizeof(status))==0;
        return disabled && reported ? 0 : 1;
    }
    Descriptor directory(OpenPairingStore(root.Get(), false, StoreOwner(), StoreGroup()));
    StoreState record{};
    const auto read = directory.Get() >= 0 ? ReadPairingStore(directory.Get(), record, StoreOwner(), StoreGroup()) :
        (directory.Get() == -ENOENT ? PolicyRead::Missing : PolicyRead::Invalid);
    RtxPendingIdentity pending{};
    const auto recovered=directory.Get()>=0?ReadRtxRecovery(directory.Get(),pending,StoreOwner(),StoreGroup()):
        (directory.Get()==-ENOENT?RtxRecoveryState::Missing:RtxRecoveryState::Invalid);
    directory.Reset();
    KernelBackend backend{root.Get(), Healthy};
    // A legacy BRKPRST1 file cannot populate RTX policy. The previous RTX
    // BRKRTPN1 records have no retention marker and are session-only.
    if (read == PolicyRead::Valid || recovered == RtxRecoveryState::Invalid) {
        OPENSSL_cleanse(&record,sizeof(record));
        return 1;
    }
    if (info.purpose==BROOK_PAIR_PURPOSE_BOOT) {
        OPENSSL_cleanse(&record, sizeof(record));
        if (read != PolicyRead::Missing) return 1;
        if (recovered==RtxRecoveryState::Persistent) return RecoveryWorker(root.Get(),pending).Run();
        if (recovered==RtxRecoveryState::Dormant) {
            // Session consent, and an interrupted persistent enrollment,
            // confer no boot authority. Retire them before a new Pair.
            Descriptor store(OpenPairingStore(root.Get(),false,StoreOwner(),StoreGroup()));
            return store.Get()>=0 && RevokeRtxRecovery(store.Get(),StoreOwner(),StoreGroup())==0 ? 0 : 1;
        }
        return 0;
    }
    if (recovered==RtxRecoveryState::Dormant || recovered==RtxRecoveryState::Persistent) {
        OPENSSL_cleanse(&record, sizeof(record));
        if (read != PolicyRead::Missing) return 1;
        return RecoveryWorker(root.Get(), pending).Run();
    }
    if (read == PolicyRead::Invalid) backend.health = NoEntropyOrStore;
    Worker worker(backend, read, record);
    OPENSSL_cleanse(&record, sizeof(record));
    return worker.Run();
}

} // namespace brook::debug_pairing

#if !defined(BROOK_PAIRING_WORKER_HOST_PEER)
int main()
{
    return brook::debug_pairing::WorkerMain();
}
#endif
