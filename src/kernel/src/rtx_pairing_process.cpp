#include "rtx_pairing_process.h"

#include "../../shared/brook_debug_pairing_worker.h"
#include "pipe.h"
#include "process.h"
#include "rtx_pairing_worker_image.h"
#include "usb_system.h"
#include "vfs.h"

namespace brook {

bool RtxPairingProcessMatches(const RtxPairingProcessIdentity& identity, const Process* task)
{
    // PID and incarnation survive exec. The original loaded address-space
    // identity prevents a replacement image from using the control syscall.
    return task && !task->isThread && task->addressSpace && !task->uid && !task->euid &&
        identity.incarnation && identity.addressSpace && task->pid == identity.pid &&
        task->incarnation == identity.incarnation && task->addressSpace->identity == identity.addressSpace;
}

int RtxPairingPrepareProcess(RtxPairingProcess& result)
{
    if (result.task || result.actions) return -22;
    Vnode* root = UsbSystemPairingOpenRoot();
    if (!root) return -19;

    ExecutableImage image{};
    const int loaded = RtxPairingReadWorker(image);
    if (loaded) {
        VfsRelease(root);
        return loaded;
    }
    PipeBuffer* actions = PipeBufferCreate(PIPE_BUF_DEFAULT_SIZE);
    OpenFile* directory = actions ? OpenFileCreate(0) : nullptr;
    Process* worker = nullptr;
    if (directory) {
        actions->readers = actions->writers = 1;
        FdEntry fds[3]{};
        fds[0].type = FdType::Pipe;
        fds[0].handle = actions;
        fds[1].type = fds[2].type = FdType::DevNull;
        const char* argv[]{RtxPairingWorkerPath, nullptr};
        const char* env[]{nullptr};
        worker = ProcessCreateExecutable(image, 1, argv, 0, env, fds, 0, 0);
    }
    FreeExecutableImage(&image);
    if (!worker) {
        VfsRelease(root);
        if (directory) OpenFileRelease(directory);
        if (actions) PipeBufferDestroy(actions);
        return -12;
    }

    auto& input = worker->fds[0];
    auto& backing = worker->fds[BROOK_PAIRING_WORKER_ROOT_FD];
    FdReleaseOwnedEntry(backing);
    backing = {};
    backing.type = FdType::Vnode;
    backing.handle = root;
    backing.file = directory;
    __builtin_memcpy(backing.dirPath, "/nix/", sizeof("/nix/"));
    // Neither private descriptor survives exec. Authority is also bound to the
    // original address space in case the replacement happens before dispatch.
    input.fdFlags = backing.fdFlags = 1;
    __atomic_store_n(&worker->addressSpace->dumpable, false, __ATOMIC_RELEASE);
    const RtxPairingProcessIdentity identity{
        worker->pid, worker->incarnation, worker->addressSpace->identity
    };
    if (!UsbSystemPairingBackingAvailable() || !RtxPairingProcessMatches(identity,worker)) {
        ProcessDiscardUnpublished(worker);
        PipeReleaseEnd(actions,true);
        return -19;
    }
    result = {worker, actions, identity};
    return 0;
}

} // namespace brook
