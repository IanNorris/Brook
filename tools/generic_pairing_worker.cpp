// Generic (Dell) pairing worker, protocol v1. The Dell kernel loads it as
// /nix/boot/BRKPAIR.ELF (src/kernel/src/debug_pairing_worker.cpp). The RTX
// worker (protocol v4) is tools/debug_pairing_worker.cpp. Build with
// scripts/build_debug_pairing_worker.py --generic.
#include "brook_generic_pairing_worker.h"
#include "debug_pairing_controller.h"
#include "debug_pairing_local_prompt.h"
#include "debug_pairing_store.h"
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
enum BrokerFlag : uint32_t { ExistingLegacy = 1 };

enum DisplayState : uint8_t { Unavailable, Off, Ready, CodeVisible, Enrolling, Paired };

int PrivateCall(unsigned operation, void* data = nullptr, size_t length = 0)
{
    return int(syscall(BROOK_SYS_DEBUG_PAIRING_WORKER, operation, data, length, 0, 0, 0));
}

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

constexpr char SetupIntent[] = "brook-remote-debugging-intent";

int OpenSetupPrompt(int root)
{
    struct stat directoryStat{}, rootStat{}, fileStat{};
    Descriptor directory(openat(root, "etc", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.Get() < 0 || fstat(root, &rootStat) || fstat(directory.Get(), &directoryStat) ||
        directoryStat.st_uid || directoryStat.st_gid || (directoryStat.st_mode & 0022) ||
        directoryStat.st_dev != rootStat.st_dev) return -1;

    Descriptor file(openat(directory.Get(), SetupIntent, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (file.Get() < 0 || fstat(file.Get(), &fileStat) || fileStat.st_uid || fileStat.st_gid ||
        fileStat.st_mode != (S_IFREG | 0644) || fileStat.st_nlink != 1 ||
        fileStat.st_dev != rootStat.st_dev || fileStat.st_size != 7) return -1;
    char bytes[8]{};
    const ssize_t size = read(file.Get(), bytes, sizeof(bytes));
    if (size != 7 || std::memcmp(bytes, "prompt\n", 7)) return -1;
    return dup(directory.Get());
}

bool SetPairPolicy(const StoreState& record)
{
    uint8_t bytes[StoreStateBytes]{};
    const bool success = EncodeStoreState(bytes, record) &&
        PrivateCall(BROOK_PAIRING_WORKER_POLICY, bytes, sizeof(bytes)) == 0;
    OPENSSL_cleanse(bytes, sizeof(bytes));
    return success;
}

struct KernelBackend {
    int root = -1;
    Health health = Healthy;

    static bool Random(uint8_t* bytes, size_t size, void*) { return RAND_bytes(bytes, size) == 1; }

    static bool Store(const StoreState& record, void* data)
    {
        auto& backend = *static_cast<KernelBackend*>(data);
        Descriptor directory(OpenPairingStore(backend.root, true));
        if (directory.Get() < 0 || WritePairingStore(directory.Get(), record)) {
            backend.health = NoEntropyOrStore;
            return false;
        }
        if (!SetPairPolicy(record)) {
            backend.health = NoBridgePolicy;
            return false;
        }
        return true;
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
    Worker(KernelBackend& backend, PolicyRead read, bool legacy, const StoreState& record)
        : backend_(backend), controller_({Now, KernelBackend::Random, KernelBackend::Store,
                                         KernelBackend::Fence, &backend},
                                         backend.root >= 0, read, legacy, record) {}

    int Run(int initialPrompt);

private:
    bool RefreshEndpoint();
    bool Publish();
    bool Apply();
    Health OpenListener();
    void ClosePeer();
    void DropListener();

    KernelBackend& backend_;
    PairingController controller_;
    PairingEndpoint endpoint_{1, {}, {4, 210}, {}};
    Descriptor listener_;
    int accepted_ = -1;
    std::optional<PairingTransport> transport_;
    BrookPairingWorkerRequest request_{};
    size_t actionBytes_ = 0;
};

bool Worker::RefreshEndpoint()
{
    BrookPairingWorkerInfo info{};
    if (PrivateCall(BROOK_PAIRING_WORKER_INFO, &info, sizeof(info)) ||
        info.version != BROOK_PAIRING_WORKER_VERSION) return false;
    std::memcpy(endpoint_.boot, info.boot, sizeof(info.boot));
    std::memcpy(endpoint_.address, info.address, sizeof(info.address));
    std::memcpy(endpoint_.bridgePort, info.bridge_port, sizeof(info.bridge_port));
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
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(CommandBridgePort + wire::PairingPortOffset);
    std::memcpy(&address.sin_addr, endpoint_.address, sizeof(address.sin_addr));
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
    if (request_.action > BROOK_PAIR_REMOVE ||
        wire::Nonzero(request_.reserved, sizeof(request_.reserved))) return false;
    constexpr Action actions[]{Action::ShowCode, Action::NewCode, Action::Dismiss, Action::Disable, Action::Remove};
    const Action action = actions[request_.action];
    const bool opening = action == Action::ShowCode || action == Action::NewCode;
    backend_.health = Healthy;
    const uint64_t generation = request_.generation ? request_.generation : controller_.Generation();
    DropListener();
    if (opening && !RefreshEndpoint()) backend_.health = NoAddress;
    if (!controller_.ApplyLocal(action, generation, request_.index) && !backend_.health)
        backend_.health = NoEntropyOrStore;
    if (opening && !backend_.health) {
        backend_.health = OpenListener();
        if (backend_.health) (void)controller_.ApplyLocal(Action::Dismiss, controller_.Generation());
    }
    return Publish();
}

int Worker::Run(int initialPrompt)
{
    Descriptor prompt(initialPrompt);
    const uint64_t start = Now(nullptr);
    constexpr uint64_t PromptWaitMs = 60 * 1000;
    if (!Publish()) return 1;
    for (;;) {
        if (prompt.Get() >= 0) {
            const uint64_t now = Now(nullptr);
            if (now == MaxMonotonicValue || now - start >= PromptWaitMs || controller_.Enabled()) {
                prompt.Reset();
            } else if (!BrookRequestLocalPairingPrompt()) {
                // Consumed advisory prompt. Failure only permits another
                // local confirmation dialog on a later clean boot.
                if (!unlinkat(prompt.Get(), SetupIntent, 0)) (void)fsync(prompt.Get());
                prompt.Reset();
            }
        }
        const bool serving = listener_.Get() >= 0 || accepted_ >= 0;
        pollfd events[]{
            {0, POLLIN, 0},
            {accepted_ < 0 ? listener_.Get() : -1, POLLIN, 0},
            {accepted_, short(transport_ && transport_->WantsWrite() ? POLLOUT : POLLIN), 0},
        };
        const int ready = poll(events, 3, serving || prompt.Get() >= 0 ? 250 : -1);
        if (ready < 0) { if (errno == EINTR) continue; return 1; }
        if (events[0].revents) { if (!Apply()) return 1; continue; }

        const auto previous = endpoint_;
        if (listener_.Get() >= 0 &&
            (!RefreshEndpoint() || std::memcmp(previous.address, endpoint_.address, sizeof(endpoint_.address)))) {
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

} // namespace
} // namespace brook::debug_pairing

int main()
{
    using namespace brook::debug_pairing;
    BrookPairingWorkerInfo info{};
    if (PrivateCall(BROOK_PAIRING_WORKER_INFO, &info, sizeof(info)) ||
        info.version != BROOK_PAIRING_WORKER_VERSION || !wire::Nonzero(info.boot, sizeof(info.boot))) return 1;
    Descriptor root(open("/nix", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
    if (root.Get() < 0) return 1;
    Descriptor directory(OpenPairingStore(root.Get(), false));
    StoreState record{};
    const auto read = directory.Get() >= 0 ? ReadPairingStore(directory.Get(), record) :
        (directory.Get() == -ENOENT ? PolicyRead::Missing : PolicyRead::Invalid);
    KernelBackend backend{root.Get(), Healthy};
    if (read == PolicyRead::Valid && !SetPairPolicy(record)) return 1;
    if (read == PolicyRead::Invalid && !KernelBackend::Fence(&backend)) return 1;
    if (read == PolicyRead::Missing && (info.flags & ExistingLegacy) &&
        PrivateCall(BROOK_PAIRING_WORKER_LEGACY_MISSING)) return 1;
    Worker worker(backend, read, (info.flags & ExistingLegacy) != 0, record);
    OPENSSL_cleanse(&record, sizeof(record));
    const int prompt = read == PolicyRead::Missing && !(info.flags & ExistingLegacy) ? OpenSetupPrompt(root.Get()) : -1;
    return worker.Run(prompt);
}
