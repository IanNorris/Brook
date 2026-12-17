#pragma once

// ---------------------------------------------------------------------------
// File-descriptor table primitives (BRO-156).
//
// Extracted from process.cpp so the core slot logic can be exercised by a
// real-code host test (src/tests/test_fd_table) without booting a kernel —
// the same approach used for the futex waiter pool (BRO-160).
//
// These operate directly on an FdEntry[] + its SpinLock rather than on a
// Process, so they carry no kernel dependencies beyond <stdint.h> and the
// (host-compilable) plain SpinLock. process.cpp wraps them as
// FdAlloc/FdFree/FdGet/FdClaim taking a Process*.
//
// Concurrency: every operation runs under the supplied lock. The important
// invariant for correctness on SMP is that FdTableClaim() atomically reads
// AND clears a slot, so that when two threads race to close() the same fd,
// exactly one observes a non-None slot and is therefore the sole owner
// responsible for unref'ing/freeing the underlying handle. The previous
// FdGet()+FdFree() split dropped the lock in between, allowing a double-free.
// ---------------------------------------------------------------------------

#include <stdint.h>

#include "spinlock.h"
#include "open_file.h"

namespace brook {

// Maximum number of open file descriptors per process.
// Stock browsers exceed 256 descriptors with a single media-heavy tab. Keep
// this capacity consistent with the reported RLIMIT_NOFILE and poll/select.
static constexpr uint32_t MAX_FDS = 1024;

enum class FdType : uint8_t
{
    None = 0,
    Vnode,         // Regular VFS file
    DevFramebuf,   // /dev/fb0
    DevKeyboard,   // /dev/keyboard
    Pipe,          // pipe() read/write end
    DevNull,       // /dev/null — discard writes, EOF on read
    DevUrandom,    // /dev/urandom — RDRAND-backed random bytes
    SyntheticMem,  // In-memory synthetic file (e.g. /etc/passwd)
    Socket,        // Network socket (UDP/TCP)
    DevTty,        // /dev/tty — bidirectional terminal (read=stdin pipe, write=stdout pipe)
    EventFd,       // eventfd — uint64 counter for event notification
    DevDsp,        // /dev/dsp — OSS audio output
    EpollFd,       // epoll instance
    TimerFd,       // timerfd — timer-based event notification
    MemFd,         // memfd_create — anonymous in-memory file
    UnixSocket,    // AF_UNIX domain socket
    DevKlog,       // /dev/klog — kernel log ring buffer reader
    DevDri,        // /dev/dri/renderD128 — virtio-gpu DRM render node (GL shim)
    DrmPrime,      // DRM PRIME dmabuf handle — a capability wrapping a shared virgl resource (gres)
    DebugSerial,   // Direct debug UART output; initially fd 3, preserved by dup/fork
    CompositorScene, // Scene capability; fd aliases own a shared close handle
    SyncFile,      // Immutable completed GPU timeline fence, Linux sync_file ABI
    SignalFd,      // Read pending signals for the calling task through a shared mask
    Path,          // O_PATH metadata-only VFS reference; never data I/O
    NetlinkSocket, // AF_NETLINK read-only NETLINK_ROUTE datagram endpoint
    DebugConsole,  // Explicit diagnostic text output to serial + kernel log pane
    BlockDevice,   // Explicitly admitted maintenance-mode block device
    DevIntelDri,   // Intel render file; not published until backend admission
    IntelPrime,    // Capability retaining one Intel GEM buffer
    IntelSyncObj,  // Capability retaining an Intel DRM sync object
    DevZero,       // /dev/zero (1:5) — zero-filled reads, discarded writes
    DevFull,       // /dev/full (1:7) — zero-filled reads, writes fail ENOSPC
    DevNvDri,      // /dev/dri/renderD130 — nouveau uAPI on GSP-RM (M5, nv_drm.h)
    DevHidraw,     // One open report queue for a FIDO authenticator
    NvPrime,       // dmabuf of one renderD130 GEM BO (nv_drm_prime.h Shared, one reference)
    Inotify,       // inotify instance (inotify.h InotifyHandle, one reference)
    Pidfd,         // pidfd (pidfd.h PidfdHandle, one reference): a process or thread by id+incarnation
};

// One descriptor slot. type/handle/flags are the immutable identity of the
// open file description and are copied into every alias; the shared mutable
// state (offset, status flags) lives in *file (H-20, see open_file.h).
struct FdEntry
{
    FdType   type;
    uint8_t  flags;        // Immutable per description: pipe direction, TTY-pipe marker
    uint8_t  fdFlags;      // Per-descriptor flags: FD_CLOEXEC (bit 0)
    uint8_t  closing;      // BRO-156: a close() raced an active pin; the slot's
                           // teardown is deferred to the last FdPut. While set,
                           // FdGetRef/Pin refuses the slot (no new users).
    uint32_t pinCount;     // BRO-156: active fget/fput pins. A slot with pinCount>0
                           // must not be cleared or reused; close() defers until 0.
    void*    handle;       // VFS Vnode* or device-specific state
    OpenFile* file;        // Shared description state; one reference per live slot
    char     dirPath[64];  // Bounded diagnostic label only; directory resolution uses retained vnode
};

// Linux O_* status flags of the slot's open file description (F_GETFL view).
inline uint32_t FdStatus(const FdEntry* fd) { return OpenFileStatus(fd->file); }

// Scalar reporting only; the caller protects the descriptor against reuse.
inline void FdDiagnosticPath(const FdEntry& fd,char* out,uint32_t capacity)
{
    if(!out || !capacity)return;
    static const char* names[]={"none","file","fb","kbd","pipe","/dev/null","/dev/urandom",
        "mem","socket","tty","eventfd","dsp","epoll","timerfd","memfd","unix","klog"};
    const auto type=static_cast<uint8_t>(fd.type);
    const char* text=fd.dirPath;
    if (!text[0]) {
        switch (fd.type) {
        case FdType::DevZero: text="/dev/zero"; break;
        case FdType::DevFull: text="/dev/full"; break;
        case FdType::SyncFile: text="anon_inode:sync_file"; break;
        case FdType::IntelSyncObj: text="anon_inode:syncobj_file"; break;
        case FdType::DrmPrime: case FdType::IntelPrime: case FdType::NvPrime: text="anon_inode:dmabuf"; break;
        case FdType::DevDri: text="/dev/dri/renderD128"; break;
        case FdType::DevIntelDri: text="/dev/dri/renderD129"; break;
        case FdType::DevNvDri: text="/dev/dri/renderD130"; break;
        default: text=type<sizeof(names)/sizeof(names[0])?names[type]:"?"; break;
        }
    }
    const uint32_t limit=fd.dirPath[0]?sizeof(fd.dirPath)-1:capacity-1;
    uint32_t i=0;for(;i+1<capacity && i<limit && text[i];++i)out[i]=text[i];out[i]=0;
}

// Outcome of an FdTableClose: either the slot was claimed-and-cleared right now
// (caller must finalize *out immediately), or its teardown was deferred to the
// last in-flight FdTableUnpin, or the fd was already unused/closing.
enum class FdCloseResult : uint8_t
{
    NotFound,    // fd out of range, unused, or already closing → -EBADF
    ClaimedNow,  // slot cleared; *out filled; caller finalizes the handle now
    Deferred,    // slot still pinned; marked closing; finalize happens at last unpin
};

// Snapshot of a slot's owning state captured atomically while the slot is
// cleared. Returned by FdTableClaim so the (single) winning closer can unref
// the handle outside the lock.
struct FdClaimResult
{
    FdType   type;
    void*    handle;
    uint8_t  flags;
    OpenFile* file;   // the slot's description reference, released with the handle
};

// Runs at logical close under the FD lock, before the slot becomes closing or
// is replaced. Must not sleep/allocate/free. Resource finalization is separate.
using FdLogicalClose = void (*)(const FdEntry&,void*);

// Reset a slot to the unused state. Caller must hold the table lock.
inline void FdSlotClear(FdEntry& e)
{
    e.type        = FdType::None;
    e.flags       = 0;
    e.fdFlags     = 0;
    e.closing     = 0;
    e.handle      = nullptr;
    e.pinCount    = 0;
    e.file        = nullptr;
    e.dirPath[0]  = '\0';
}

// Allocate the lowest free slot for (type, handle). Returns the fd index, or
// -1 if the table is full (caller maps to -EMFILE). The slot adopts `file`.
inline int FdTableAlloc(FdEntry* fds, SpinLock* lock, FdType type, void* handle,
                        OpenFile* file = nullptr)
{
    SpinLockAcquire(lock);
    for (uint32_t i = 0; i < MAX_FDS; ++i)
    {
        if (fds[i].type == FdType::None)
        {
            fds[i].type        = type;
            fds[i].flags       = 0;
            fds[i].fdFlags     = 0;
            fds[i].closing     = 0;
            fds[i].pinCount    = 0;
            fds[i].handle      = handle;
            fds[i].file        = file;
            fds[i].dirPath[0]  = '\0';
            SpinLockRelease(lock);
            return static_cast<int>(i);
        }
    }
    SpinLockRelease(lock);
    return -1;
}

// The caller pins source. Retain its handle and open file description before
// making a fully initialized duplicate visible, under the same lock as
// allocation and close operations. The duplicate shares source->file.
inline int FdTableDuplicatePinned(FdEntry* fds, SpinLock* lock, const FdEntry* source,
                                 uint32_t minimum, uint8_t fdFlags,
                                 void (*retain)(FdEntry*))
{
    SpinLockAcquire(lock);
    for (uint32_t i = minimum; i < MAX_FDS; ++i) {
        if (fds[i].type != FdType::None) continue;
        FdEntry copy = *source;
        copy.pinCount = 0;
        copy.closing = 0;
        copy.fdFlags = fdFlags;
        if (retain) retain(&copy);
        fds[i] = copy;
        SpinLockRelease(lock);
        return static_cast<int>(i);
    }
    SpinLockRelease(lock);
    return -1;
}

// Publish an already-owned descriptor. On failure ownership remains with the
// caller. A pinned destination cannot be replaced while pins name its slot.
inline int FdTablePublishOwned(FdEntry* fds, SpinLock* lock, const FdEntry& owned,
                              uint32_t minimum, int replacement, FdClaimResult* retired,
                              void (*published)(int, const FdEntry&) = nullptr,
                              FdLogicalClose closing = nullptr,void* context = nullptr,
                              bool pinAtPublication = false)
{
    SpinLockAcquire(lock);
    int target = replacement;
    if (target < 0) {
        for (uint32_t i = minimum; i < MAX_FDS; ++i)
            if (fds[i].type == FdType::None) { target = static_cast<int>(i); break; }
    }
    if (target < 0 || target >= static_cast<int>(MAX_FDS)) {
        SpinLockRelease(lock); return -24;
    }
    if (fds[target].pinCount || fds[target].closing) {
        SpinLockRelease(lock); return -16;
    }
    if (retired) *retired = {fds[target].type, fds[target].handle, fds[target].flags, fds[target].file};
    if (closing && fds[target].type!=FdType::None) closing(fds[target],context);
    FdEntry copy = owned;
    copy.pinCount = pinAtPublication ? 1 : 0;
    copy.closing = 0;
    fds[target] = copy;
    if (published) published(target, copy);
    SpinLockRelease(lock);
    return target;
}

// Publish two already-owned descriptors (pipe(), socketpair()) in the two
// lowest free slots under one lock: both become visible or neither does, so
// a full table never leaves a half-published pair to roll back by number.
// Returns 0 with the numbers in out[0..1], or -24 (EMFILE) with ownership of
// both entries left with the caller.
inline int FdTablePublishPair(FdEntry* fds, SpinLock* lock, const FdEntry& first,
                              const FdEntry& second, int out[2],
                              void (*published)(int, const FdEntry&) = nullptr)
{
    SpinLockAcquire(lock);
    int slots[2] = {-1, -1};
    for (uint32_t i = 0, found = 0; i < MAX_FDS && found < 2; ++i)
        if (fds[i].type == FdType::None) slots[found++] = static_cast<int>(i);
    if (slots[1] < 0) { SpinLockRelease(lock); return -24; }
    const FdEntry* owned[2] = {&first, &second};
    for (int k = 0; k < 2; ++k) {
        FdEntry copy = *owned[k];
        copy.pinCount = 0;
        copy.closing = 0;
        fds[slots[k]] = copy;
        if (published) published(slots[k], copy);
        out[k] = slots[k];
    }
    SpinLockRelease(lock);
    return 0;
}

// The caller adopts the publication pin and must unpin exactly once. This
// prevents close/reuse between publishing an fd and copying it to userspace.
inline int FdTablePublishOwnedPinned(FdEntry* fds, SpinLock* lock, const FdEntry& owned)
{
    return FdTablePublishOwned(fds, lock, owned, 0, -1, nullptr,
                               nullptr, nullptr, nullptr, true);
}

// The destination is private and initially empty. Retain each immutable copy
// (handle and shared open file description) under the source lock; callers
// unwind any completed copies on failure.
inline bool FdTableForkSnapshot(FdEntry* dst, FdEntry* src, SpinLock* lock,
                                bool (*retain)(FdEntry*),
                                void (*published)(int, const FdEntry&) = nullptr)
{
    SpinLockAcquire(lock);
    for (uint32_t i = 0; i < MAX_FDS; ++i) {
        if (src[i].type == FdType::None || src[i].closing) continue;
        FdEntry copy = src[i];
        copy.pinCount = 0;
        copy.closing = 0;
        if (!retain(&copy)) { SpinLockRelease(lock); return false; }
        dst[i] = copy;
        if (published) published(static_cast<int>(i), copy);
    }
    SpinLockRelease(lock);
    return true;
}

// Unconditionally clear a slot after the caller takes ownership of its handle.
inline void FdTableFree(FdEntry* fds, SpinLock* lock, int fd)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return;
    SpinLockAcquire(lock);
    FdSlotClear(fds[fd]);
    SpinLockRelease(lock);
}

// Return a pointer to a live slot, or nullptr if the fd is out of range or
// unused. NOTE: this drops the lock before returning — it remains subject to
// the TOCTOU described in BRO-156 for callers that dereference the handle.
// New code touching the handle should migrate to the ref-counted fget/fput
// path; FdTableGet survives for scalar-only callers.
inline FdEntry* FdTableGet(FdEntry* fds, SpinLock* lock, int fd)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return nullptr;
    SpinLockAcquire(lock);
    if (fds[fd].type == FdType::None)
    {
        SpinLockRelease(lock);
        return nullptr;
    }
    SpinLockRelease(lock);
    return &fds[fd];
}

// Atomically read-and-clear a slot. Returns true and fills *out exactly once
// across concurrent callers racing on the same fd; all other callers see the
// slot already None and return false. This makes close() safe against a
// sibling thread closing the same fd: only the winner unref's the handle.
inline bool FdTableClaim(FdEntry* fds, SpinLock* lock, int fd, FdClaimResult* out,
                         FdLogicalClose closing = nullptr,void* context = nullptr)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return false;
    SpinLockAcquire(lock);
    if (fds[fd].type == FdType::None)
    {
        SpinLockRelease(lock);
        return false;
    }
    if (closing && !fds[fd].closing) closing(fds[fd],context);
    if (out)
    {
        out->type   = fds[fd].type;
        out->handle = fds[fd].handle;
        out->flags  = fds[fd].flags;
        out->file   = fds[fd].file;
    }
    FdSlotClear(fds[fd]);
    SpinLockRelease(lock);
    return true;
}

// ---------------------------------------------------------------------------
// Pinned fget/fput path (BRO-156).
//
// FdTableGet above returns a raw pointer after dropping the lock — a sibling
// thread can then close() the fd and free the underlying handle while the
// first thread is still dereferencing it (a UAF that widens dramatically on
// paths that *sleep* mid-operation, e.g. a 500ms blocking /dev/dsp write).
//
// The pin protocol closes that window without holding the table lock across a
// sleeping operation (which is impossible — the handle ops block):
//
//   * FdTablePin(fd)   live & not-closing → pinCount++ and return the slot.
//   * FdTableUnpin(fd) pinCount-- ; if that was the last pin AND a close was
//                      deferred, snapshot+clear the slot and return true so the
//                      caller finalizes the handle outside the lock.
//   * FdTableClose(fd) if unpinned, claim+clear immediately (ClaimedNow); if
//                      pinned, set `closing` and defer teardown to the last
//                      unpin (Deferred); otherwise NotFound.
//
// While pinned, the slot cannot be cleared or reused, so the returned pointer
// (and the handle it names) stays valid for the duration of the operation.
// ---------------------------------------------------------------------------

// Pin a live slot for use, returning a pointer that stays valid until the
// matching FdTableUnpin. Returns nullptr if the fd is out of range, unused, or
// already closing (a close is pending and no new users are admitted).
inline FdEntry* FdTablePin(FdEntry* fds, SpinLock* lock, int fd)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return nullptr;
    SpinLockAcquire(lock);
    if (fds[fd].type == FdType::None || fds[fd].closing)
    {
        SpinLockRelease(lock);
        return nullptr;
    }
    fds[fd].pinCount++;
    SpinLockRelease(lock);
    return &fds[fd];
}

// Release a pin taken by FdTablePin. If this drops the last pin on a slot whose
// close() was deferred, snapshot the owning state into *out, clear the slot,
// and return true — the caller must then finalize (unref/free) the handle
// outside the lock, exactly as the immediate-close path does. Returns false in
// all other cases (still pinned, or no deferred close pending).
inline bool FdTableUnpin(FdEntry* fds, SpinLock* lock, int fd, FdClaimResult* out)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return false;
    SpinLockAcquire(lock);
    if (fds[fd].pinCount > 0)
        fds[fd].pinCount--;
    bool finalize = false;
    if (fds[fd].pinCount == 0 && fds[fd].closing)
    {
        if (out)
        {
            out->type   = fds[fd].type;
            out->handle = fds[fd].handle;
            out->flags  = fds[fd].flags;
            out->file   = fds[fd].file;
        }
        FdSlotClear(fds[fd]);
        finalize = true;
    }
    SpinLockRelease(lock);
    return finalize;
}

// Close a slot. If it is unpinned, atomically claim-and-clear it now and fill
// *out (ClaimedNow) — equivalent to FdTableClaim. If it is pinned, mark it
// `closing` (refusing further pins) and leave the owning state in place so the
// last FdTableUnpin can finalize it (Deferred). If already unused or closing,
// return NotFound. Exactly one caller across racing close()s observes a live,
// non-closing slot, so the handle is torn down exactly once.
inline FdCloseResult FdTableClose(FdEntry* fds, SpinLock* lock, int fd, FdClaimResult* out,
                                 FdLogicalClose closing = nullptr,void* context = nullptr)
{
    if (fd < 0 || fd >= static_cast<int>(MAX_FDS)) return FdCloseResult::NotFound;
    SpinLockAcquire(lock);
    if (fds[fd].type == FdType::None || fds[fd].closing)
    {
        SpinLockRelease(lock);
        return FdCloseResult::NotFound;
    }
    if (closing) closing(fds[fd],context);
    if (fds[fd].pinCount > 0)
    {
        fds[fd].closing = 1;
        SpinLockRelease(lock);
        return FdCloseResult::Deferred;
    }
    if (out)
    {
        out->type   = fds[fd].type;
        out->handle = fds[fd].handle;
        out->flags  = fds[fd].flags;
        out->file   = fds[fd].file;
    }
    FdSlotClear(fds[fd]);
    SpinLockRelease(lock);
    return FdCloseResult::ClaimedNow;
}

} // namespace brook
