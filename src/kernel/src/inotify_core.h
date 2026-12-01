#pragma once
// inotify_core.h -- watch registry and per-instance event queues (Linux
// inotify(7) semantics). Pure data structure: no locks, scheduler or user
// memory. inotify.cpp serializes every call under one sleeping lock and owns
// waiter wakeups; the host test drives it directly.
#include <stdint.h>
#include "inotify_key.h"

extern "C" void* kmalloc(uint64_t size);
extern "C" void kfree(void* ptr);

namespace brook {

// Linux <sys/inotify.h> values (names differ so the host test can include it).
static constexpr uint32_t InotifyAccess = 0x1, InotifyModify = 0x2, InotifyAttrib = 0x4,
    InotifyCloseWrite = 0x8, InotifyCloseNoWrite = 0x10, InotifyOpen = 0x20,
    InotifyMovedFrom = 0x40, InotifyMovedTo = 0x80, InotifyCreate = 0x100,
    InotifyDelete = 0x200, InotifyDeleteSelf = 0x400, InotifyMoveSelf = 0x800,
    InotifyUnmount = 0x2000, InotifyQueueOverflow = 0x4000, InotifyIgnored = 0x8000,
    InotifyOnlyDir = 0x1000000, InotifyDontFollow = 0x2000000, InotifyExclUnlink = 0x4000000,
    InotifyMaskCreate = 0x10000000, InotifyMaskAdd = 0x20000000, InotifyIsDir = 0x40000000,
    InotifyOneShot = 0x80000000;
static constexpr uint32_t InotifyAllEvents = 0xfff;
// Bits inotify_add_watch accepts (Linux ALL_INOTIFY_BITS plus the flags).
// Linux's ALL_INOTIFY_BITS also contains the output-only IN_UNMOUNT, IN_Q_OVERFLOW,
// IN_IGNORED and IN_ISDIR; GLib passes IN_UNMOUNT (mask 0x1002fce), so accept and ignore them.
static constexpr uint32_t InotifyWatchBits = InotifyAllEvents | InotifyUnmount | InotifyQueueOverflow |
    InotifyIgnored | InotifyIsDir | InotifyOnlyDir | InotifyDontFollow |
    InotifyExclUnlink | InotifyMaskCreate | InotifyMaskAdd | InotifyOneShot;
// Reported regardless of the watch mask.
static constexpr uint32_t InotifyAlwaysReported = InotifyUnmount | InotifyQueueOverflow | InotifyIgnored;

// Linux defaults: fs.inotify.max_queued_events / max_user_instances /
// max_user_watches (watches as on current kernels with >= 8 GiB of RAM).
static constexpr uint32_t InotifyMaxQueuedEvents = 16384;
static constexpr uint32_t InotifyMaxUserInstances = 128;
static constexpr uint32_t InotifyMaxUserWatches = 65536;

struct InotifyEvent {
    InotifyEvent* next;
    int32_t wd;
    uint32_t mask, cookie, len; // len: NUL-padded name bytes, a multiple of 16
    char name[1];               // len bytes when len != 0
};
static constexpr uint32_t InotifyEventHeader = 16; // struct inotify_event

struct InotifyInstance;
struct InotifyWatch {
    InotifyWatch* nextHash;
    InotifyWatch* nextOwned;
    InotifyInstance* owner;
    InotifyKey key;
    int32_t wd;
    uint32_t mask;
};

struct InotifyInstance {
    InotifyWatch* watches = nullptr;
    int32_t lastWd = 0;
    uint32_t watchCount = 0;
    InotifyEvent* head = nullptr;
    InotifyEvent* tail = nullptr;
    uint32_t events = 0; // queued records, including an overflow marker
    uint32_t bytes = 0;  // FIONREAD
    uint32_t uid = 0;
    // Linux keeps one preallocated overflow event per group; so does Brook,
    // so an allocation failure can still be reported.
    InotifyEvent overflow{nullptr, -1, InotifyQueueOverflow, 0, 0, {0}};
    bool overflowQueued = false;
    void* waiters = nullptr; // owned by inotify.cpp
    // EPOLLET "in" generation: advanced for every queued record (Linux
    // wakes the group's wait queue per event). Monotonic.
    uint64_t generation = 0;
};

class InotifyRegistry {
public:
    static constexpr uint32_t Buckets = 256;
    // Lock-free prefilter: watches per hash bucket. A zero count proves no
    // watch exists on any key in that bucket, so VFS hooks skip the lock.
    uint32_t bucketWatches[Buckets]{};
    uint32_t totalWatches = 0;
    uint32_t maxQueued = InotifyMaxQueuedEvents;
    uint32_t maxUserWatches = InotifyMaxUserWatches;
    uint32_t maxUserInstances = InotifyMaxUserInstances;
    void (*ready)(InotifyInstance*) = nullptr; // an instance became readable

    bool mayWatch(const InotifyKey& key) const {
        return key.valid() && __atomic_load_n(&bucketWatches[key.hash() % Buckets], __ATOMIC_ACQUIRE);
    }

    // Per-user instance accounting (EMFILE beyond max_user_instances).
    int acquireInstance(uint32_t uid) {
        User* user = findUser(uid, true);
        if (!user) return -12;
        if (user->instances >= maxUserInstances) return -24;
        ++user->instances;
        return 0;
    }

    // Returns the watch descriptor, or -errno.
    int addWatch(InotifyInstance* owner, const InotifyKey& key, uint32_t mask) {
        if (!key.valid()) return -22;
        if ((mask & ~InotifyWatchBits) || !(mask & InotifyWatchBits)) return -22;
        if ((mask & InotifyMaskAdd) && (mask & InotifyMaskCreate)) return -22;
        const uint32_t stored = mask & (InotifyAllEvents | InotifyExclUnlink | InotifyOneShot);
        for (auto* w = buckets[key.hash() % Buckets]; w; w = w->nextHash) {
            if (w->owner != owner || !(w->key == key)) continue;
            if (mask & InotifyMaskCreate) return -17;
            w->mask = (mask & InotifyMaskAdd) ? (w->mask | stored) : stored;
            return w->wd;
        }
        User* user = findUser(owner->uid, true);
        if (!user) return -12;
        if (user->watches >= maxUserWatches) return -28; // ENOSPC
        int32_t wd = nextWd(owner);
        if (wd < 0) return -28;
        auto* w = static_cast<InotifyWatch*>(kmalloc(sizeof(InotifyWatch)));
        if (!w) return -12;
        const uint32_t bucket = key.hash() % Buckets;
        *w = {buckets[bucket], owner->watches, owner, key, wd, stored};
        buckets[bucket] = w;
        owner->watches = w;
        ++owner->watchCount;
        ++user->watches;
        __atomic_fetch_add(&totalWatches, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&bucketWatches[bucket], 1u, __ATOMIC_RELEASE);
        owner->lastWd = wd;
        return wd;
    }

    int removeWatch(InotifyInstance* owner, int32_t wd) {
        for (auto* w = owner->watches; w; w = w->nextOwned)
            if (w->wd == wd) { drop(w, true); return 0; }
        return -22;
    }

    // Deliver mask (one event bit, optionally IN_ISDIR) to every watch on key.
    // A name marks an event about an entry in the watched directory.
    void notify(const InotifyKey& key, uint32_t mask, uint32_t cookie = 0, const char* name = nullptr) {
        if (!mayWatch(key)) return;
        InotifyWatch* oneshot[16];
        uint32_t oneshots = 0;
        const uint32_t bits = mask & ~InotifyIsDir;
        for (auto* w = buckets[key.hash() % Buckets]; w; w = w->nextHash) {
            if (!(w->key == key)) continue;
            if (!(w->mask & bits) && !(bits & InotifyAlwaysReported)) continue;
            enqueue(w->owner, w->wd, mask, cookie, name);
            if ((w->mask & InotifyOneShot) && oneshots < 16) oneshot[oneshots++] = w;
        }
        for (uint32_t i = 0; i < oneshots; ++i) drop(oneshot[i], true);
    }

    // The inode is gone (last link removed) or its filesystem unmounted:
    // report mask, then IN_IGNORED, and drop every watch on it.
    void removeKey(const InotifyKey& key, uint32_t mask) {
        if (!mayWatch(key)) return;
        if (mask) notify(key, mask);
        for (;;) {
            InotifyWatch* found = nullptr;
            for (auto* w = buckets[key.hash() % Buckets]; w && !found; w = w->nextHash)
                if (w->key == key) found = w;
            if (!found) return;
            drop(found, true);
        }
    }

    // IN_UNMOUNT then IN_IGNORED for every watch on the backing.
    void unmount(const void* backing) {
        if (!__atomic_load_n(&totalWatches, __ATOMIC_ACQUIRE)) return;
        for (;;) {
            InotifyWatch* found = nullptr;
            for (uint32_t b = 0; b < Buckets && !found; ++b)
                for (auto* w = buckets[b]; w && !found; w = w->nextHash)
                    if (w->key.backing == backing) found = w;
            if (!found) return;
            enqueue(found->owner, found->wd, InotifyUnmount, 0, nullptr);
            drop(found, true);
        }
    }

    // Final close: discard watches (no IN_IGNORED, nobody can read) and events.
    void releaseInstance(InotifyInstance* owner) {
        while (owner->watches) drop(owner->watches, false);
        while (owner->head) {
            auto* event = owner->head;
            owner->head = event->next;
            if (event != &owner->overflow) kfree(event);
        }
        owner->tail = nullptr;
        owner->events = owner->bytes = 0;
        owner->overflowQueued = false;
        if (User* user = findUser(owner->uid, false); user && user->instances) --user->instances;
    }

    // Copy whole records into out. Returns bytes, 0 if empty, or -EINVAL when
    // the first record does not fit (Linux read(2) on inotify).
    int read(InotifyInstance* owner, uint8_t* out, uint32_t capacity) {
        uint32_t used = 0;
        while (owner->head) {
            auto* event = owner->head;
            const uint32_t size = InotifyEventHeader + event->len;
            if (size > capacity - used) {
                if (!used) return -22;
                break;
            }
            int32_t header[4] = {event->wd, static_cast<int32_t>(event->mask),
                                 static_cast<int32_t>(event->cookie), static_cast<int32_t>(event->len)};
            copy(out + used, header, sizeof(header));
            if (event->len) copy(out + used + InotifyEventHeader, event->name, event->len);
            used += size;
            owner->head = event->next;
            if (!owner->head) owner->tail = nullptr;
            --owner->events;
            owner->bytes -= size;
            if (event == &owner->overflow) { owner->overflowQueued = false; event->next = nullptr; }
            else kfree(event);
        }
        return static_cast<int>(used);
    }

private:
    InotifyWatch* buckets[Buckets]{};
    struct User { uint32_t uid, instances, watches; bool used; };
    User users[64]{};

    User* findUser(uint32_t uid, bool create) {
        User* empty = nullptr;
        for (auto& user : users) {
            if (user.used && user.uid == uid) return &user;
            if (!user.used && !empty) empty = &user;
        }
        if (!create || !empty) return nullptr;
        *empty = {uid, 0, 0, true};
        return empty;
    }

    static void copy(void* to, const void* from, uint32_t n) {
        auto* d = static_cast<uint8_t*>(to);
        auto* s = static_cast<const uint8_t*>(from);
        for (uint32_t i = 0; i < n; ++i) d[i] = s[i];
    }

    static bool sameName(const InotifyEvent* event, const char* name, uint32_t length) {
        if (!name) return !event->len;
        if (event->len < length + 1) return false;
        for (uint32_t i = 0; i < length; ++i) if (event->name[i] != name[i]) return false;
        return !event->name[length];
    }

    static int32_t nextWd(InotifyInstance* owner) {
        // Cyclic allocation like Linux idr_alloc_cyclic; skip live numbers.
        int32_t candidate = owner->lastWd;
        for (uint32_t attempts = 0; attempts < 1u << 20; ++attempts) {
            candidate = candidate >= 0x7fffffff ? 1 : candidate + 1;
            bool used = false;
            for (auto* w = owner->watches; w && !used; w = w->nextOwned) used = w->wd == candidate;
            if (!used) return candidate;
        }
        return -1;
    }

    void append(InotifyInstance* owner, InotifyEvent* event) {
        event->next = nullptr;
        if (owner->tail) owner->tail->next = event;
        else owner->head = event;
        owner->tail = event;
        ++owner->events;
        owner->bytes += InotifyEventHeader + event->len;
        __atomic_fetch_add(&owner->generation, 1, __ATOMIC_ACQ_REL);
        if (ready) ready(owner);
    }

    void queueOverflow(InotifyInstance* owner) {
        if (owner->overflowQueued) return;
        owner->overflowQueued = true;
        append(owner, &owner->overflow);
    }

    void enqueue(InotifyInstance* owner, int32_t wd, uint32_t mask, uint32_t cookie, const char* name) {
        uint32_t length = 0;
        if (name) while (name[length] && length < 255) ++length;
        const uint32_t padded = name ? ((length + 1 + 15) & ~15u) : 0;
        // Linux merges an event identical to the queue tail.
        if (auto* tail = owner->tail; tail && tail != &owner->overflow && tail->wd == wd &&
            tail->mask == mask && tail->cookie == cookie && sameName(tail, name, length)) return;
        if (owner->events >= maxQueued) { queueOverflow(owner); return; }
        auto* event = static_cast<InotifyEvent*>(kmalloc(sizeof(InotifyEvent) + padded));
        if (!event) { queueOverflow(owner); return; }
        event->wd = wd;
        event->mask = mask;
        event->cookie = cookie;
        event->len = padded;
        for (uint32_t i = 0; i < padded; ++i) event->name[i] = i < length ? name[i] : 0;
        append(owner, event);
    }

    void unlinkWatch(InotifyWatch* watch) {
        const uint32_t bucket = watch->key.hash() % Buckets;
        auto** link = &buckets[bucket];
        while (*link && *link != watch) link = &(*link)->nextHash;
        if (*link) *link = watch->nextHash;
        auto** owned = &watch->owner->watches;
        while (*owned && *owned != watch) owned = &(*owned)->nextOwned;
        if (*owned) *owned = watch->nextOwned;
        __atomic_fetch_sub(&bucketWatches[bucket], 1u, __ATOMIC_RELEASE);
    }

    void drop(InotifyWatch* watch, bool ignored) {
        auto* owner = watch->owner;
        const int32_t wd = watch->wd;
        unlinkWatch(watch);
        --owner->watchCount;
        __atomic_fetch_sub(&totalWatches, 1u, __ATOMIC_RELEASE);
        if (User* user = findUser(owner->uid, false); user && user->watches) --user->watches;
        kfree(watch);
        if (ignored) enqueue(owner, wd, InotifyIgnored, 0, nullptr);
    }
};

} // namespace brook
