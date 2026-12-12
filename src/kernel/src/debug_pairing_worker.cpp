#include "debug_pairing_worker.h"

#include "../../shared/brook_generic_pairing_worker.h"
#include "apic.h"
#include "compositor.h"
#include "debug_bridge_v3.h"
#include "debug_overlay.h"
#include "debug_pairing.h"
#include "exec_image.h"
#include "klog.h"
#include "monocypher.h"
#include "net.h"
#include "pipe.h"
#include "process.h"
#include "scheduler.h"
#include "session_lock.h"
#include "shutdown.h"
#include "string.h"
#include "sync/kmutex.h"
#include "update/debug_pairing_state.h"
#include "update/bridge_v3.h"
#include "user_copy.h"
#include "vfs.h"

namespace brook {
namespace {

constexpr char WorkerPath[] = "/nix/boot/BRKPAIR.ELF";
constexpr uint64_t WorkerLimit = 2 * 1024 * 1024;
constexpr uint32_t LegacyPolicy = 1;
KMutex workerLock{};
PipeBuffer* actions = nullptr;
uint16_t workerPid = 0;
uint64_t workerIncarnation = 0;
uint8_t bootId[16]{};
bool inheritedLegacy = false;
bool requestPending = false;
debug_pairing::LocalAction pendingAction{};
debug_pairing::LocalStatus current{};
debug_pairing::LocalView nativeView{};

struct WorkerLock {
    WorkerLock() { KMutexLock(&workerLock); }
    ~WorkerLock() { KMutexUnlock(&workerLock); }
};

bool MatchesWorker(const Process* p)
{
    return p && p->pid == workerPid && p->incarnation == workerIncarnation && workerIncarnation;
}

void Repaint()
{
    CompositorMarkDirty();
    CompositorWake();
}

void FillHex(char* output, const uint8_t* source, size_t size)
{
    constexpr char Hex[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        output[i * 2] = Hex[source[i] >> 4];
        output[i * 2 + 1] = Hex[source[i] & 15];
    }
    output[2 * size] = '\0';
}

bool ValidSnapshot(const BrookPairingWorkerStatus& status)
{
    using debug_pairing::LocalState;
    if (status.version != BROOK_PAIRING_WORKER_VERSION || status.reserved ||
        status.error > BROOK_PAIR_BRIDGE_ERROR || !status.generation || status.state > uint8_t(LocalState::Paired) ||
        status.operator_count > debug_pairing::StoreOperators ||
        debug_pairing::wire::Nonzero(status.padding, sizeof(status.padding))) return false;
    const auto state = static_cast<LocalState>(status.state);
    if (state == LocalState::CodeVisible) {
        if (status.error || status.expires <= ApicTickCount() || !status.code_generation ||
            !status.device_fingerprint[0] || !status.address[0] || !status.words[0] || !status.qr[0] ||
            status.device_fingerprint[sizeof(status.device_fingerprint) - 1] ||
            status.address[sizeof(status.address) - 1] || status.words[sizeof(status.words) - 1] ||
            status.qr[sizeof(status.qr) - 1]) return false;
    } else if (status.expires || status.code_generation ||
        debug_pairing::wire::Nonzero(reinterpret_cast<const uint8_t*>(status.device_fingerprint), sizeof(status.device_fingerprint)) ||
        debug_pairing::wire::Nonzero(reinterpret_cast<const uint8_t*>(status.address), sizeof(status.address)) ||
        debug_pairing::wire::Nonzero(reinterpret_cast<const uint8_t*>(status.words), sizeof(status.words)) ||
        debug_pairing::wire::Nonzero(reinterpret_cast<const uint8_t*>(status.qr), sizeof(status.qr))) {
        return false;
    }
    for (unsigned i = 0; i < debug_pairing::StoreOperators; ++i)
        if (debug_pairing::wire::Nonzero(status.operator_fingerprints[i], 32) != (i < status.operator_count))
            return false;
    return true;
}

bool CacheSnapshot(const BrookPairingWorkerStatus& status)
{
    using debug_pairing::LocalState;
    if (!ValidSnapshot(status) || status.generation < current.stateGeneration) return false;
    const auto state = static_cast<LocalState>(status.state);
    if (requestPending && status.generation == current.stateGeneration) return false;
    if (state == LocalState::CodeVisible) {
        const bool opening = requestPending && (pendingAction == debug_pairing::LocalAction::EnableOrPair ||
                                                pendingAction == debug_pairing::LocalAction::NewCode);
        if (!opening && nativeView.codeGeneration != status.code_generation)
            return requestPending && pendingAction == debug_pairing::LocalAction::Dismiss;
    }
    current = {};
    current.state = state;
    current.stateGeneration = status.generation;
    current.operatorCount = status.operator_count;
    current.expiryMs = status.expires;
    current.error = status.error;
    for (unsigned i = 0; i < current.operatorCount; ++i)
        FillHex(current.operators[i].fingerprint, status.operator_fingerprints[i], 32);
    crypto_wipe(&nativeView, sizeof(nativeView));
    if (state == LocalState::CodeVisible) {
        nativeView.stateGeneration = status.generation;
        nativeView.codeGeneration = status.code_generation;
        nativeView.expiryMs = status.expires;
        memcpy(nativeView.fingerprint, status.device_fingerprint, sizeof(nativeView.fingerprint));
        memcpy(nativeView.address, status.address, sizeof(nativeView.address));
        memcpy(nativeView.words, status.words, sizeof(nativeView.words));
        memcpy(nativeView.qr, status.qr, sizeof(nativeView.qr));
    }
    requestPending = false;
    return true;
}

bool WriteAhead(const BrookPairingWorkerRequest& request)
{
    if (!actions || !__atomic_load_n(&actions->readers, __ATOMIC_ACQUIRE)) return false;
    const auto length = sizeof(request);
    if (actions->write(reinterpret_cast<const char*>(&request), length, true) != length) return false;
    PipePollNotify(actions, pipe_poll_bits::In);
    return true;
}

}

namespace debug_pairing {

LocalStatus ReadStatus()
{
    WorkerLock lock;
    return current;
}

bool ReadLocalView(LocalView& out)
{
    WorkerLock lock;
    if (!nativeView.codeGeneration || SessionLocked() || nativeView.expiryMs <= ApicTickCount()) return false;
    out = nativeView;
    return true;
}

int ApplyLocalAction(const ActionTarget& target)
{
    WorkerLock lock;
    if (!actions || !workerIncarnation || requestPending ||
        target.stateGeneration != current.stateGeneration) return -116;
    if (target.action == LocalAction::Remove && target.operatorIndex >= current.operatorCount) return -22;
    if (target.action > LocalAction::Remove) return -22;
    const BrookPairingWorkerRequest request{uint8_t(target.action), target.operatorIndex, {}, target.stateGeneration};
    if (!WriteAhead(request)) return -5;
    requestPending = true;
    pendingAction = target.action;
    crypto_wipe(&nativeView, sizeof(nativeView));
    if (target.action == LocalAction::Disable || target.action == LocalAction::Remove)
        DebugBridgeV3RevokeLocalPairing();
    if (target.action == LocalAction::EnableOrPair || target.action == LocalAction::NewCode) {
        current.state = LocalState::Enrolling;
    }
    return 0;
}

} // namespace debug_pairing

void DebugPairingStartCheckedWorker()
{
    if (!ShutdownLaunchAllowed() || !DebugBridgeV3ReadPairingBootId(bootId)) return;
    Vnode* vnode = nullptr;
    char path[sizeof(WorkerPath)]{};
    ExecutableImage image{};
    VnodeStat entry{};
    int error = VfsOpenExecutable(WorkerPath, &vnode, path, sizeof(path));
    if (!error && strcmp(path, WorkerPath)) error = -13;
    if (!error) error = VfsStat(vnode, &entry);
    if (!error && (entry.uid || entry.gid || (entry.mode & 0170022) != 0100000 ||
                   !entry.size || entry.size > WorkerLimit)) error = -13;
    if (!error) error = ReadExecutableImage(vnode, &image);
    if (vnode) VfsClose(vnode);
    if (error) {
        KLog("debug-pairing: checked worker unavailable (%d)", error);
        return;
    }
    char interpreter[2]{};
    if (!ElfMainInterpreter(image.data, image.size, interpreter, sizeof(interpreter)) || interpreter[0]) {
        FreeExecutableImage(&image);
        KLog("debug-pairing: checked worker must be static");
        return;
    }
    PipeBuffer* pipe = PipeBufferCreate(PIPE_BUF_DEFAULT_SIZE);
    Process* worker = nullptr;
    if (pipe) {
        pipe->readers = pipe->writers = 1;
        FdEntry fds[3]{};
        fds[0].type = FdType::Pipe;
        fds[0].handle = pipe;
        fds[1].type = fds[2].type = FdType::DevNull;
        const char* argv[]{WorkerPath, nullptr};
        const char* env[]{nullptr};
        worker = ProcessCreateExecutable(image, 1, argv, 0, env, fds, 0, 0);
    }
    FreeExecutableImage(&image);
    if (!worker) {
        if (pipe) PipeBufferDestroy(pipe);
        KLog("debug-pairing: cannot create checked worker");
        return;
    }
    FdReleaseOwnedEntry(worker->fds[3]);
    worker->fds[3] = {};
    {
        WorkerLock lock;
        if (actions || !ShutdownLaunchAllowed()) {
            ProcessDiscardUnpublished(worker);
            PipeReleaseEnd(pipe, true);
            return;
        }
        actions = pipe;
        workerPid = worker->pid;
        workerIncarnation = worker->incarnation;
        inheritedLegacy = DebugBridgeV3HasMeasuredLegacyPairingPolicy();
    }
    SchedulerAddProcess(worker);
}

void DebugPairingCancelWorkerCode()
{
    using namespace debug_pairing;
    WorkerLock lock;
    if (!nativeView.codeGeneration &&
        !(requestPending && (pendingAction == LocalAction::EnableOrPair ||
                             pendingAction == LocalAction::NewCode))) return;
    const BrookPairingWorkerRequest cancel{BROOK_PAIR_DISMISS, 0, {}, 0};
    crypto_wipe(&nativeView, sizeof(nativeView));
    if (!WriteAhead(cancel)) return;
    pendingAction = LocalAction::Dismiss;
    requestPending = true;
}

void DebugPairingWorkerExiting(const Process* worker)
{
    PipeBuffer* pipe;
    {
        WorkerLock lock;
        if (!MatchesWorker(worker)) return;
        DebugBridgeV3RevokeLocalPairing();
        current = {};
        crypto_wipe(&nativeView, sizeof(nativeView));
        pipe = actions;
        actions = nullptr;
        workerPid = 0;
        workerIncarnation = 0;
        requestPending = false;
    }
    PipeReleaseEnd(pipe, true);
    Repaint();
}

int64_t sys_brook_debug_pairing_worker(uint64_t operation, uint64_t userAddress,
                                       uint64_t size, uint64_t, uint64_t, uint64_t)
{
    {
        WorkerLock lock;
        if (!MatchesWorker(ProcessCurrent())) return -13;
    }
    if (operation == BROOK_PAIRING_WORKER_INFO && size == sizeof(BrookPairingWorkerInfo)) {
        BrookPairingWorkerInfo info{};
        info.version = BROOK_PAIRING_WORKER_VERSION;
        info.flags = inheritedLegacy ? LegacyPolicy : 0;
        memcpy(info.boot, bootId, sizeof(info.boot));
        if (const auto* interface = NetGetIf()) memcpy(info.address, &interface->ipAddr, sizeof(info.address));
        info.bridge_port[0] = 4;
        info.bridge_port[1] = 210;
        return CopyToUser(userAddress, &info, sizeof(info)) ? 0 : -14;
    }
    if (operation == BROOK_PAIRING_WORKER_STATUS && size == sizeof(BrookPairingWorkerStatus)) {
        BrookPairingWorkerStatus status{};
        if (!CopyFromUser(&status, userAddress, sizeof(status))) return -14;
        bool accepted;
        {
            WorkerLock lock;
            accepted = CacheSnapshot(status);
        }
        crypto_wipe(&status, sizeof(status));
        if (!accepted) return -22;
        Repaint();
        return 0;
    }
    if (operation == BROOK_PAIRING_WORKER_LEGACY_MISSING && !userAddress && !size) {
        if (!inheritedLegacy || !DebugBridgeV3ResumeMeasuredLegacyPairingPolicy()) return -13;
        DebugTcpSpawn();
        return 0;
    }
    if (operation == BROOK_PAIRING_WORKER_FENCE && !userAddress && !size) {
        DebugBridgeV3RevokeLocalPairing();
        return DebugBridgeV3LocalCommandsDrained() && DebugTcpStoppedForPairing() ? 0 : -11;
    }
    if (operation == BROOK_PAIRING_WORKER_POLICY && size == debug_pairing::StoreStateBytes) {
        using namespace debug_pairing;
        uint8_t bytes[StoreStateBytes]{};
        StoreState state{};
        const bool copied = CopyFromUser(bytes, userAddress, sizeof(bytes));
        const bool ok = copied && DecodeStoreState(bytes, state) && DebugBridgeV3PublishLocalPairing(state);
        crypto_wipe(bytes, sizeof(bytes));
        crypto_wipe(&state, sizeof(state));
        if (!ok) return copied ? -22 : -14;
        DebugTcpSpawn();
        return 0;
    }
    return -22;
}

} // namespace brook
