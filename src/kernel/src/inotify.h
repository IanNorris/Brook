#pragma once
// inotify.h -- Linux inotify(7) for Brook: VFS hooks, descriptor operations
// and the read-only /proc/sys/fs/inotify limits. See inotify_core.h for the
// registry, inotify.cpp for locking and syscalls.
#include <stdint.h>
#include "inotify_key.h"

namespace brook {

struct Process;
struct InotifyHandle;

// Hooks. All are cheap when no watch can match (one atomic per key) and must
// be called without spinlocks held: delivery takes a sleeping lock and may
// allocate. VFS callers hold at most the namespace transaction.
//
// Report mask (one event bit, optionally IN_ISDIR) to watches on object, and
// with name to watches on parent (events about a directory entry).
void InotifyNotify(const InotifyKey& object, const InotifyKey& parent, const char* name,
                   uint32_t mask, uint32_t cookie = 0);
// The inode lost its last link: IN_DELETE_SELF, then IN_IGNORED.
void InotifyObjectRemoved(const InotifyKey& object);
// The filesystem backing is going away: IN_UNMOUNT, then IN_IGNORED.
void InotifyBackingGone(const void* backing);
// Cookie pairing one rename's IN_MOVED_FROM and IN_MOVED_TO.
uint32_t InotifyNextCookie();
// True when at least one watch exists anywhere.
bool InotifyActive();
// Possible watch on this key (lock-free bucket count); false proves none.
bool InotifyMayWatch(const InotifyKey& key);

// /proc/sys/fs/inotify: 0 max_queued_events, 1 max_user_instances, 2 max_user_watches.
uint64_t InotifyLimitValue(uint32_t index);

// Descriptor operations (FdType::Inotify handles).
void InotifyRef(InotifyHandle* handle);
void InotifyUnref(InotifyHandle* handle);
uint32_t InotifyReady(InotifyHandle* handle, uint32_t events);
// EPOLLET generation (queued records), loaded before InotifyReady.
uint64_t InotifyGeneration(InotifyHandle* handle);
uint32_t InotifyPending(InotifyHandle* handle); // FIONREAD bytes
int64_t InotifyReadUser(InotifyHandle* handle, uint64_t address, uint64_t length, bool nonblock);

// Registration of one blocking poll/epoll/read on several inotify handles.
struct InotifyWaitNode;
struct InotifyWaitGroup {
    InotifyWaitNode* nodes = nullptr;
    InotifyWaitGroup() = default;
    InotifyWaitGroup(const InotifyWaitGroup&) = delete;
    InotifyWaitGroup& operator=(const InotifyWaitGroup&) = delete;
    // Register before the final readiness check; false on allocation failure.
    bool add(InotifyHandle* handle, Process* process);
    ~InotifyWaitGroup();
};

} // namespace brook
