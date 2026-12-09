// Host interop peer for RTX keyless pairing (G12).
//
// One process stands in for the device: the real worker (tools/
// debug_pairing_worker.cpp, built with BROOK_PAIRING_WORKER_HOST_PEER) runs on
// a thread, its private syscalls reach the real kernel dispatcher, IPC and
// v3 bridge (rtx_pairing_worker_syscall/ipc, debug_bridge_v3) through an
// in-process shim, and the v3 Command listener serves real TCP on loopback.
// The local runtime (WP1) is emulated by control lines on stdin. It is a
// test tool only: it prints the pairing code so the harness can hand it to
// a private, temporary MC. Never point it at real hardware or a live MC.
#include "debug_bridge_v3.h"
#include "memory/physical_memory.h"
#include "net.h"
#include "pipe.h"
#include "process.h"
#include "rtx_pairing_start.h"
#include "rtx_pairing_worker_ipc.h"
#include "rtx_pairing_worker_lease.h"
#include "rtx_pairing_worker_syscall.h"
#include "sync/kmutex.h"
#include "update/debug_pairing_state.h"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/random.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace brook::debug_pairing { int WorkerMain(); }

namespace {
using namespace brook;

std::mutex kernelMutex;
uint16_t commandPort = 0, pairingPort = 0;
uint8_t advertised[4]{10, 0, 2, 15};
char epoch[33]{};
std::atomic<bool> backing{true};
std::atomic<uint64_t> volume{1};

Process task{};
AddressSpaceState space{};
uint64_t incarnation = 100;
RtxPairingStartupProof proof{1, 1, 1, 1};
RtxPairingWorkerIpc ipc;
RtxPairingWorkerAttachment attachment{};
std::atomic<int> approvals{0};

thread_local DebugReplyWriter replyWriter = nullptr;
thread_local void* replyContext = nullptr;

uint64_t Monotonic()
{
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000 + uint64_t(now.tv_nsec) / 1000000;
}

RtxPairingStartupProof ReadProof(void*) { return proof; }

BrookPairingWorkerInfo Endpoint(void*)
{
    BrookPairingWorkerInfo info{};
    std::memcpy(info.address, advertised, sizeof(advertised));
    info.bridge_port[0] = 1234 >> 8;
    info.bridge_port[1] = 1234 & 0xff;
    return info;
}

// The local controller's admission of the exact guarded candidate. The real
// runtime (WP1) checks its own protected-panel state here.
bool Approve(void*, uint64_t, uint64_t, uint64_t)
{
    ++approvals;
    return true;
}

RtxPairingWorkerService service{&ipc, &attachment, nullptr, ReadProof, Endpoint, Approve};
}

// ---- kernel environment shims -------------------------------------------
bool RdrandU64(uint64_t* out) { return getrandom(out, sizeof(*out), 0) == sizeof(*out); }
extern "C" void* kmalloc(uint64_t size) { return std::calloc(1, size); }
extern "C" void kfree(void* pointer) { std::free(pointer); }

namespace brook {
uint64_t ApicTickCount() { return Monotonic(); }
extern "C" void SchedulerSleepMs(uint32_t ms) { usleep(ms * 1000); }
int SockRecv(int socket, void* out, uint32_t length, bool)
{
    const ssize_t got = recv(socket, out, length, MSG_DONTWAIT);
    if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? -11 : -5;
    return int(got);
}
int SockSendBefore(int socket, const void* source, uint32_t length, uint64_t)
{
    const ssize_t sent = send(socket, source, length, MSG_NOSIGNAL);
    return sent < 0 ? -5 : int(sent);
}
int SockSendUntil(int socket, const void* source, uint32_t length, uint64_t deadline)
{
    return SockSendBefore(socket, source, length, deadline);
}
bool DebugEpochInitialize(const char* proposal) { std::memcpy(epoch, proposal, sizeof(epoch)); return true; }
bool DebugEpochMatches(const char* expected) { return !std::strcmp(epoch, expected); }
bool UsbSystemPairingBackingAvailable() { return backing; }
uint64_t UsbSystemPairingCheckedVolume() { return backing ? volume.load() : 0; }
bool DebugChannelSetReplyWriter(DebugReplyWriter writer, void* context, bool, bool)
{
    replyWriter = writer;
    replyContext = context;
    return true;
}
void DebugChannelClearReplyWriter() { replyWriter = nullptr; replyContext = nullptr; }
void DebugPresenceRequestBegin(uint32_t) {}
void DebugPresenceRequestEnd() {}
void DebugHandleCommand(const char* command, uint32_t length)
{
    // "@<id> <verb...>": reply with the bridge envelope and an echo.
    std::string text(command, length);
    const size_t space = text.find(' ');
    const std::string id = text.substr(1, space - 1), body = text.substr(space + 1);
    std::string reply = "BRIDGE_BEGIN " + id + "\n{\"host_peer\":true,\"command\":\"" + body +
                        "\"}\nBRIDGE_END " + id + "\n";
    if (replyWriter) replyWriter(replyContext, reply.data(), uint32_t(reply.size()));
}
const char* BuildGitHash() { return "host-peer"; }
extern "C" void KPrintf(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
}
void KMutexInit(KMutex*) {}
void KMutexLock(KMutex*) { kernelMutex.lock(); }
void KMutexUnlock(KMutex*) { kernelMutex.unlock(); }
Process* ProcessCurrent() { return &task; }
uint64_t CopyFromUserBytes(void* out, uint64_t in, uint64_t bytes)
{
    if (!in) return 0;
    std::memcpy(out, reinterpret_cast<const void*>(in), bytes);
    return bytes;
}
uint64_t CopyToUserBytes(uint64_t out, const void* in, uint64_t bytes)
{
    if (!out) return 0;
    std::memcpy(reinterpret_cast<void*>(out), in, bytes);
    return bytes;
}
void PipePollNotify(PipeBuffer*, uint32_t) {}
bool RtxPairingProcessMatches(const RtxPairingProcessIdentity& identity, const Process* current)
{
    return current == &task && identity.incarnation == task.incarnation && identity.pid == task.pid &&
        current->addressSpace && current->addressSpace->identity == identity.addressSpace;
}
// The painter is linked through the syscall unit but never reached here.
PhysicalAddress PmmAllocPagesBelow(uint64_t, uint64_t, MemTag, uint16_t, PmmOwner) { return PhysicalAddress(0); }
void PmmFreePage(PhysicalAddress) {}
}

namespace brook::debug_pairing {
int HostPairingWorkerCall(unsigned operation, void* data, size_t length)
{
    const int64_t result = sys_brook_rtx_pairing_worker(operation, reinterpret_cast<uint64_t>(data), length, 0, 0, 0);
    if (result >= 0) return int(result);
    errno = int(-result);
    return -1;
}

void HostPairingListenAddress(int, sockaddr_in& address)
{
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(pairingPort);
}
}

// ---- peer runtime -------------------------------------------------------
namespace {
int rootFd = -1, actionWriter = -1;
std::thread worker;
std::atomic<bool> running{false};
std::atomic<int> exitCode{-1};
uint64_t guarded = 10;

void Say(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

// Moves kernel-written actions from the private pipe to the worker's fd 0.
void Pump()
{
    char bytes[256];
    for (;;) {
        uint32_t got;
        {
            std::lock_guard<std::mutex> lock(kernelMutex);
            got = attachment.actions ? attachment.actions->read(bytes, sizeof(bytes)) : 0;
        }
        if (!got) return;
        if (write(actionWriter, bytes, got) != ssize_t(got)) return;
    }
}

bool Kernel(const BrookPairingWorkerRequest& request)
{
    std::lock_guard<std::mutex> lock(kernelMutex);
    return attachment.actions && attachment.actions->write(reinterpret_cast<const char*>(&request),
                                                           sizeof(request), true) == sizeof(request);
}

void Reap()
{
    if (!worker.joinable()) return;
    worker.join();
    g_rtxPairingWorkerLease.Retire(task.incarnation);
    const bool collected = RtxPairingCollectWorkerExit(service, task.incarnation, proof.serviceGeneration);
    {
        std::lock_guard<std::mutex> lock(kernelMutex);
        if (attachment.actions) PipeBufferDestroy(attachment.actions);
        attachment = {};
    }
    if (actionWriter >= 0) close(actionWriter);
    actionWriter = -1;
    Say("WORKER_EXIT rc=%d collected=%d", exitCode.load(), collected ? 1 : 0);
}

bool Fail(const char* step)
{
    std::fprintf(stderr, "peer: worker start failed at %s (errno %d)\n", step, errno);
    return false;
}

bool Start()
{
    if (running) return true;
    Reap();
    int raw[2], pipeFds[2];
    if (pipe2(raw, O_CLOEXEC)) return Fail("pipe");
    // Above the worker's fixed fd 0 and fd 3, so the dup2 calls below
    // cannot close one of these by accident.
    for (int i = 0; i < 2; ++i) {
        pipeFds[i] = fcntl(raw[i], F_DUPFD_CLOEXEC, 20);
        close(raw[i]);
    }
    task.pid = 7;
    task.incarnation = ++incarnation;
    task.addressSpace = &space;
    space.identity = 15 + incarnation;
    attachment.actions = PipeBufferCreate(PIPE_BUF_DEFAULT_SIZE);
    if (!attachment.actions) return Fail("actions");
    attachment.actions->readers = attachment.actions->writers = 1;
    attachment.identity = {task.pid, task.incarnation, space.identity};
    attachment.proof = proof;
    if (!DebugBridgeV3ReadPairingBootId(attachment.boot)) return Fail("boot");
    if (!g_rtxPairingWorkerLease.Arm(task.incarnation)) return Fail("lease");
    const auto publication = RtxPairingWorkerServicePublication(service);
    if (!publication.bind(publication.context, attachment)) return Fail("bind");
    // The worker owns fd 0 (actions) and fd 3 (checked root) in this process.
    if (dup2(pipeFds[0], 0) < 0) return Fail("fd0");
    if (dup2(rootFd, BROOK_PAIRING_WORKER_ROOT_FD) < 0) return Fail("fd3");
    close(pipeFds[0]);
    actionWriter = pipeFds[1];
    running = true;
    exitCode = -1;
    worker = std::thread([] {
        exitCode = debug_pairing::WorkerMain();
        running = false;
    });
    return true;
}

template<typename Predicate> bool WaitFor(Predicate predicate, unsigned ms = 5000)
{
    const uint64_t until = Monotonic() + ms;
    while (Monotonic() < until) {
        Pump();
        if (predicate()) return true;
        usleep(10000);
    }
    return false;
}

void Pair()
{
    if (!Start()) return Say("PAIR error=start");
    ++guarded;
    const uint64_t deadline = Monotonic() + 120000;
    if (!RtxPairingOpenWorkerService(service, task.incarnation, proof.serviceGeneration, 44, guarded, deadline))
        return Say("PAIR error=open");
    if (!Kernel({BROOK_PAIR_SHOW, 0, {}, 0})) return Say("PAIR error=action");
    debug_pairing::LocalView view{};
    if (!WaitFor([&] {
            std::lock_guard<std::mutex> lock(kernelMutex);
            return ipc.PrivateView(proof, guarded, Monotonic(), view);
        })) return Say("PAIR error=view");
    // Test-only: the harness hands these to its private MC instance.
    Say("CODE\t%s\t%s\t%s\t%s", view.qr, view.words, view.address, view.fingerprint);
}

void Restore()
{
    if (!Start()) return Say("RESTORE error=start");
    // Like the runtimes, open the code channel before knowing the record is
    // dormant; the recovery report must still win.
    ++guarded;
    (void)RtxPairingOpenWorkerService(service, task.incarnation, proof.serviceGeneration, 44, guarded,
                                      Monotonic() + 120000);
    (void)Kernel({BROOK_PAIR_SHOW, 0, {}, 0});
    BrookPairingWorkerRecovery identity{};
    if (!WaitFor([&] { return RtxPairingRuntimeRecoveryIdentity(identity); }))
        return Say("RESTORE error=identity running=%d rc=%d", running ? 1 : 0, exitCode.load());
    char prefix[9];
    for (unsigned i = 0; i < 4; ++i) std::snprintf(prefix + 2 * i, 3, "%02x", identity.device[i]);
    // The local Confirm of exactly the displayed identity.
    if (!RtxPairingConfirmRestore(identity)) return Say("RESTORE error=confirm");
    if (!WaitFor([] { return DebugBridgeV3PairedPolicyActive(); })) return Say("RESTORE error=policy");
    Say("RESTORED device=%s generation=%llu", prefix, static_cast<unsigned long long>(identity.generation));
}

void Disable()
{
    if (!Start()) return Say("DISABLE error=start");
    // A recovery worker first reports its identity; give it that moment.
    BrookPairingWorkerRecovery ignored{};
    (void)WaitFor([&] { return RtxPairingRuntimeRecoveryIdentity(ignored); }, 300);
    if (!RtxPairingRequestDisable()) return Say("DISABLE error=action");
    if (!WaitFor([] { return !running.load(); })) return Say("DISABLE error=exit");
    const int rc = exitCode;
    Reap();
    Say("DISABLED rc=%d active=%d", rc, DebugBridgeV3PairedPolicyActive() ? 1 : 0);
}

void StopWorker()
{
    if (!running) return Say("WORKER_EXIT rc=none");
    close(actionWriter); // the kernel closes the action pipe
    actionWriter = -1;
    if (!WaitFor([] { return !running.load(); })) return Say("STOP error=timeout");
    Reap();
}

void WrongBootPolicy()
{
    if (!Start()) return Say("PROBE error=start");
    BrookPairingWorkerPolicy policy{};
    policy.kind = BROOK_PAIR_POLICY_RESTORED;
    policy.recovery_generation = 1;
    if (getrandom(policy.boot, sizeof(policy.boot), 0) != ssize_t(sizeof(policy.boot))) return Say("PROBE error=random");
    const int64_t result = sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_POLICY,
                                                        reinterpret_cast<uint64_t>(&policy), sizeof(policy), 0, 0, 0);
    Say("PROBE wrong_boot_policy=%lld", static_cast<long long>(result));
}

void Serve(int listener)
{
    for (;;) {
        // A blocked accept() reserves the lowest free descriptor, which can be
        // the worker's fd 3 (dup2 then fails with EBUSY). Wait in poll().
        pollfd ready{listener, POLLIN, 0};
        if (poll(&ready, 1, -1) <= 0) continue;
        sockaddr_in peer{};
        socklen_t size = sizeof(peer);
        const int client = accept4(listener, reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC);
        if (client < 0) continue;
        DebugBridgeV3Serve(client, ntohl(peer.sin_addr.s_addr), false, ApicTickCount() + 5000);
        shutdown(client, SHUT_RDWR);
        close(client);
    }
}
}

int main(int argc, char** argv)
{
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s STATE_ROOT COMMAND_PORT PAIRING_PORT\n", argv[0]);
        return 2;
    }
    // Keep the checked root away from fd 3: each worker closes its own fd 3.
    const int opened = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    rootFd = opened >= 0 ? fcntl(opened, F_DUPFD_CLOEXEC, 10) : -1;
    if (opened >= 0) close(opened);
    commandPort = uint16_t(std::atoi(argv[2]));
    pairingPort = uint16_t(std::atoi(argv[3]));
    // Likewise the control stream and the listener: fd 3 is the worker's.
    const int control = fcntl(0, F_DUPFD_CLOEXEC, 11);
    FILE* input = control >= 0 ? fdopen(control, "r") : nullptr;
    if (rootFd < 0 || !commandPort || !pairingPort || !input) return 2;

    DebugBridgeV3Initialize();
    uint8_t boot[16]{};
    if (!DebugBridgeV3ReadPairingBootId(boot)) return 3;
    const int socketFd = socket(AF_INET, int(::__socket_type::SOCK_STREAM) | SOCK_CLOEXEC, 0);
    const int listener = socketFd >= 0 ? fcntl(socketFd, F_DUPFD_CLOEXEC, 12) : -1;
    if (socketFd >= 0) close(socketFd);
    const int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(commandPort);
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 4)) return 4;
    std::thread(Serve, listener).detach();
    char bootHex[33];
    for (unsigned i = 0; i < 16; ++i) std::snprintf(bootHex + 2 * i, 3, "%02x", boot[i]);
    Say("READY boot=%s", bootHex);

    char line[128];
    while (std::fgets(line, sizeof(line), input)) {
        line[std::strcspn(line, "\r\n")] = 0;
        if (!std::strcmp(line, "pair")) Pair();
        else if (!std::strcmp(line, "restore")) Restore();
        else if (!std::strcmp(line, "disable")) Disable();
        else if (!std::strcmp(line, "stop-worker")) StopWorker();
        else if (!std::strcmp(line, "probe-wrong-boot")) WrongBootPolicy();
        else if (!std::strcmp(line, "status"))
            Say("STATUS active=%d worker=%d approvals=%d", DebugBridgeV3PairedPolicyActive() ? 1 : 0,
                running ? 1 : 0, approvals.load());
        else if (!std::strcmp(line, "quit")) break;
        else Say("ERROR unknown=%s", line);
    }
    std::fflush(stdout);
    _exit(0); // the worker thread may still be blocked on its pipe
}
