// inotify.cpp -- inotify_init/init1/add_watch/rm_watch, descriptor read,
// readiness and wakeups, and the VFS notification entry points.
//
// Locking: one sleeping mutex (g_inotifyLock) covers the registry, every
// instance queue and every waiter list. It is a leaf below the VFS namespace
// transaction: hooks run after the backend operation returns, with at most
// FileMutationGuard held, and nothing here calls back into the VFS while
// holding it. User memory is never touched under the lock.
#include "inotify.h"
#include "inotify_core.h"

#include "syscall_internal.h"
#include "syscall_handlers.h"
#include "syscall_open.h"
#include "syscall_user_path.h"
#include "vfs_path.h"
#include "user_copy.h"
#include "sync/kmutex.h"

namespace brook {

struct InotifyWaitNode {
    InotifyHandle* handle;
    Process* process;
    InotifyWaitNode* next;      // handle waiter list
    InotifyWaitNode* nextGroup; // owning InotifyWaitGroup
};

struct InotifyHandle {
    uint32_t refs;
    InotifyInstance instance;
};

static KMutex g_inotifyLock;
static InotifyRegistry g_inotify;
static uint32_t g_inotifyCookie;

struct InotifyGuard {
    InotifyGuard() { KMutexLock(&g_inotifyLock); }
    ~InotifyGuard() { KMutexUnlock(&g_inotifyLock); }
};

static void InotifyWakeLocked(InotifyInstance* instance)
{
    for (auto* n = static_cast<InotifyWaitNode*>(instance->waiters); n; n = n->next)
        WakeProcess(n->process);
}

static void InotifyInitOnce()
{
    // Static storage is zero; the callback is the only non-zero setup.
    if (!__atomic_load_n(&g_inotify.ready, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_inotify.ready, &InotifyWakeLocked, __ATOMIC_RELEASE);
}

bool InotifyActive() { return __atomic_load_n(&g_inotify.totalWatches, __ATOMIC_ACQUIRE) != 0; }
bool InotifyMayWatch(const InotifyKey& key) { return g_inotify.mayWatch(key); }

void InotifyNotify(const InotifyKey& object, const InotifyKey& parent, const char* name,
                   uint32_t mask, uint32_t cookie)
{
    const bool self = g_inotify.mayWatch(object), entry = name && g_inotify.mayWatch(parent);
    if (!self && !entry) return;
    InotifyGuard guard;
    if (self) g_inotify.notify(object, mask, cookie, nullptr);
    if (entry) g_inotify.notify(parent, mask, cookie, name);
}

void InotifyObjectRemoved(const InotifyKey& object)
{
    if (!g_inotify.mayWatch(object)) return;
    InotifyGuard guard;
    g_inotify.removeKey(object, InotifyDeleteSelf);
}

void InotifyBackingGone(const void* backing)
{
    if (!backing || !InotifyActive()) return;
    InotifyGuard guard;
    g_inotify.unmount(backing);
}

uint32_t InotifyNextCookie()
{
    uint32_t cookie = __atomic_add_fetch(&g_inotifyCookie, 1u, __ATOMIC_RELAXED);
    return cookie ? cookie : __atomic_add_fetch(&g_inotifyCookie, 1u, __ATOMIC_RELAXED);
}

uint64_t InotifyLimitValue(uint32_t index)
{
    return index == 0 ? g_inotify.maxQueued : index == 1 ? g_inotify.maxUserInstances : g_inotify.maxUserWatches;
}

void InotifyRef(InotifyHandle* handle) { __atomic_fetch_add(&handle->refs, 1u, __ATOMIC_RELAXED); }

void InotifyUnref(InotifyHandle* handle)
{
    if (!handle || __atomic_fetch_sub(&handle->refs, 1u, __ATOMIC_ACQ_REL) != 1) return;
    {
        InotifyGuard guard;
        g_inotify.releaseInstance(&handle->instance);
    }
    kfree(handle);
}

uint64_t InotifyGeneration(InotifyHandle* handle)
{
    return __atomic_load_n(&handle->instance.generation, __ATOMIC_ACQUIRE);
}

uint32_t InotifyReady(InotifyHandle* handle, uint32_t events)
{
    // POLLIN|POLLRDNORM while any record is queued; never writable.
    return __atomic_load_n(&handle->instance.events, __ATOMIC_ACQUIRE) ? (events & (0x1u | 0x40u)) : 0;
}

uint32_t InotifyPending(InotifyHandle* handle)
{
    InotifyGuard guard;
    return handle->instance.bytes;
}

bool InotifyWaitGroup::add(InotifyHandle* handle, Process* process)
{
    for (auto* n = nodes; n; n = n->nextGroup) if (n->handle == handle) return true;
    auto* n = static_cast<InotifyWaitNode*>(kmalloc(sizeof(InotifyWaitNode)));
    if (!n) return false;
    InotifyRef(handle);
    ProcessRef(process);
    {
        InotifyGuard guard;
        *n = {handle, process, static_cast<InotifyWaitNode*>(handle->instance.waiters), nodes};
        handle->instance.waiters = n;
    }
    nodes = n;
    return true;
}

InotifyWaitGroup::~InotifyWaitGroup()
{
    while (nodes) {
        auto* n = nodes;
        nodes = n->nextGroup;
        {
            InotifyGuard guard;
            auto** link = reinterpret_cast<InotifyWaitNode**>(&n->handle->instance.waiters);
            while (*link && *link != n) link = &(*link)->next;
            if (*link) *link = n->next;
        }
        ProcessUnref(n->process);
        InotifyUnref(n->handle);
        kfree(n);
    }
}

int64_t InotifyReadUser(InotifyHandle* handle, uint64_t address, uint64_t length, bool nonblock)
{
    // A record is at most 16 + 256 bytes; stage up to 64 KiB per call.
    const uint32_t capacity = static_cast<uint32_t>(length < 65536 ? length : 65536);
    if (capacity < InotifyEventHeader) return -EINVAL;
    if (!UserBufferWritable(address, capacity)) return -EFAULT;
    auto* staged = static_cast<uint8_t*>(kmalloc(capacity));
    if (!staged) return -ENOMEM;
    InotifyWaitGroup waiters;
    Process* self = ProcessCurrent();
    int result = 0;
    for (;;) {
        {
            InotifyGuard guard;
            result = g_inotify.read(&handle->instance, staged, capacity);
        }
        if (result) break;
        if (nonblock) { result = -EAGAIN; break; }
        if (HasPendingSignals()) { result = -EINTR; break; }
        // Register, then recheck before blocking; a wake between the two
        // stays pending for SchedulerBlock.
        if (!waiters.nodes && waiters.add(handle, self)) continue;
        self->wakeupTick = ApicTickCount() + (waiters.nodes ? 100 : 10);
        SchedulerBlockKillable(self);
    }
    if (result > 0 && !CopyToUser(address, staged, static_cast<uint32_t>(result))) result = -EFAULT;
    kfree(staged);
    return result;
}

// ---------------------------------------------------------------------------
// Syscalls 253 inotify_init, 294 inotify_init1, 254 inotify_add_watch,
// 255 inotify_rm_watch.
// ---------------------------------------------------------------------------

int64_t sys_inotify_init1(uint64_t flagsVal, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ENOSYS;
    constexpr uint64_t IN_NONBLOCK = 0x800, IN_CLOEXEC = 0x80000;
    if (flagsVal & ~(IN_NONBLOCK | IN_CLOEXEC)) return -EINVAL;
    KernelOperationGuard operation(proc);
    InotifyInitOnce();
    const auto actor = ProcessFileActorAcquire(proc, nullptr);
    ProcessGroupsRelease(actor.groups);
    auto* handle = static_cast<InotifyHandle*>(kmalloc(sizeof(InotifyHandle)));
    if (!handle) return -ENOMEM;
    handle->refs = 1;
    handle->instance = InotifyInstance{};
    handle->instance.uid = actor.uid;
    {
        InotifyGuard guard;
        if (int error = g_inotify.acquireInstance(actor.uid)) { kfree(handle); return error; }
    }
    FdEntry entry{};
    entry.type = FdType::Inotify;
    entry.handle = handle;
    entry.fdFlags = (flagsVal & IN_CLOEXEC) ? 1 : 0;
    const char label[] = "anon_inode:inotify";
    for (uint32_t i = 0; i < sizeof(label) && i < sizeof(entry.dirPath); ++i) entry.dirPath[i] = label[i];
    const int fd = FdPublishNew(proc, entry, static_cast<uint32_t>(flagsVal & IN_NONBLOCK));
    if (fd < 0) { InotifyUnref(handle); return -EMFILE; }
    return fd;
}

int64_t sys_inotify_init(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    return sys_inotify_init1(0, 0, 0, 0, 0, 0);
}

int64_t sys_inotify_add_watch(uint64_t fdVal, uint64_t pathAddr, uint64_t maskVal, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ENOSYS;
    const uint32_t mask = static_cast<uint32_t>(maskVal);
    if ((mask & ~InotifyWatchBits) || !(mask & InotifyWatchBits) ||
        ((mask & InotifyMaskAdd) && (mask & InotifyMaskCreate))) return -EINVAL;
    KernelOperationGuard operation(proc);
    FdRef ref(proc, static_cast<int>(fdVal));
    if (!ref) return -EBADF;
    if (ref->type != FdType::Inotify || !ref->handle) return -EINVAL;
    auto* handle = static_cast<InotifyHandle*>(ref->handle);
    PathBuffer path;
    if (int error = CopyUserPath(pathAddr, path)) return error;
    InotifyKey key{};
    {
        AtLookup lookup;
        if (int error = lookup.Init(-100, path)) return error;
        VfsPath target{};
        if (int error = VfsPathResolve(lookup.fs.root, lookup.start(), path, &target, !(mask & InotifyDontFollow)))
            return error;
        // Linux requires read permission on the watched inode.
        int error = VfsPathAccess(target, 4);
        VnodeStat stat{};
        if (!error) error = VfsPathStat(target, &stat);
        if (!error && (mask & InotifyOnlyDir) && !stat.isDir) error = -20; // ENOTDIR
        if (!error) key = VfsPathInotifyKey(target);
        VfsPathRelease(target);
        if (error) return error;
        if (!key.valid()) return -95;
    }
    InotifyGuard guard;
    return g_inotify.addWatch(&handle->instance, key, mask);
}

int64_t sys_inotify_rm_watch(uint64_t fdVal, uint64_t wdVal, uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ENOSYS;
    KernelOperationGuard operation(proc);
    FdRef ref(proc, static_cast<int>(fdVal));
    if (!ref) return -EBADF;
    if (ref->type != FdType::Inotify || !ref->handle) return -EINVAL;
    InotifyGuard guard;
    return g_inotify.removeWatch(&static_cast<InotifyHandle*>(ref->handle)->instance, static_cast<int32_t>(wdVal));
}

} // namespace brook
