// Host test for the inotify watch registry and event queues (inotify_core.h):
// wire format against <sys/inotify.h>, watch replacement/MASK_ADD/MASK_CREATE,
// parent-name delivery, coalescing, ONESHOT, IN_IGNORED, DELETE_SELF and
// UNMOUNT removal, queue overflow, short reads, limits and allocation failure.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/inotify.h>
#include <unordered_set>
#include <vector>

static std::unordered_set<void*> g_live;
static int g_failAfter = -1;
extern "C" void* kmalloc(uint64_t n)
{
    if (g_failAfter == 0) return nullptr;
    if (g_failAfter > 0) --g_failAfter;
    void* p = malloc(n);
    assert(p && g_live.insert(p).second);
    return p;
}
extern "C" void kfree(void* p)
{
    if (!p) return;
    assert(g_live.erase(p) == 1);
    free(p);
}

#include "../../kernel/src/inotify_core.h"

using namespace brook;

static_assert(InotifyModify == IN_MODIFY && InotifyAttrib == IN_ATTRIB && InotifyCloseWrite == IN_CLOSE_WRITE);
static_assert(InotifyCloseNoWrite == IN_CLOSE_NOWRITE && InotifyOpen == IN_OPEN && InotifyMovedFrom == IN_MOVED_FROM);
static_assert(InotifyMovedTo == IN_MOVED_TO && InotifyCreate == IN_CREATE && InotifyDelete == IN_DELETE);
static_assert(InotifyDeleteSelf == IN_DELETE_SELF && InotifyMoveSelf == IN_MOVE_SELF && InotifyUnmount == IN_UNMOUNT);
static_assert(InotifyQueueOverflow == IN_Q_OVERFLOW && InotifyIgnored == IN_IGNORED && InotifyIsDir == IN_ISDIR);
static_assert(InotifyOnlyDir == IN_ONLYDIR && InotifyDontFollow == IN_DONT_FOLLOW && InotifyExclUnlink == IN_EXCL_UNLINK);
static_assert(InotifyMaskAdd == IN_MASK_ADD && InotifyOneShot == IN_ONESHOT && InotifyAllEvents == IN_ALL_EVENTS);
static_assert(InotifyMaskCreate == 0x10000000 && sizeof(inotify_event) == InotifyEventHeader);

struct Record { int wd; uint32_t mask, cookie; std::string name; };

static std::vector<Record> Drain(InotifyRegistry& registry, InotifyInstance& instance, uint32_t capacity = 4096)
{
    std::vector<Record> out;
    std::vector<uint8_t> buffer(capacity);
    for (;;) {
        const uint32_t pending = instance.bytes;
        int n = registry.read(&instance, buffer.data(), capacity);
        assert(n >= 0);
        if (!n) { assert(!pending && !instance.events && !instance.head); return out; }
        for (int at = 0; at < n;) {
            inotify_event event;
            memcpy(&event, buffer.data() + at, sizeof(event));
            assert(event.len % 16 == 0);
            std::string name = event.len ? std::string(reinterpret_cast<char*>(buffer.data() + at + 16)) : "";
            if (event.len) assert(name.size() < event.len);
            out.push_back({event.wd, event.mask, event.cookie, name});
            at += sizeof(event) + event.len;
        }
    }
}

int main()
{
    int wakes = 0;
    static int* wakeCounter = &wakes;
    InotifyRegistry registry;
    registry.ready = [](InotifyInstance*) { ++*wakeCounter; };
    InotifyInstance a, b;
    a.uid = b.uid = 1000;
    assert(!registry.acquireInstance(1000) && !registry.acquireInstance(1000));
    int backingA = 0, backingB = 0, opsTag = 0;
    const InotifyKey dir{&backingA, &opsTag, 2}, file{&backingA, &opsTag, 12}, other{&backingB, &opsTag, 12};
    assert(!registry.mayWatch(dir) && !registry.mayWatch(InotifyKey{}));

    // Validation.
    assert(registry.addWatch(&a, dir, 0) == -22);
    assert(registry.addWatch(&a, dir, IN_ACCESS | 0x00800000) == -22);
    assert(registry.addWatch(&a, dir, IN_CREATE | IN_MASK_ADD | InotifyMaskCreate) == -22);
    assert(registry.addWatch(&a, InotifyKey{}, IN_CREATE) == -22);

    // Directory watch: entry events carry the name; one instance, one wd per inode.
    const int wdDir = registry.addWatch(&a, dir, IN_CREATE | IN_DELETE | IN_CLOSE_WRITE | IN_MOVE);
    assert(wdDir == 1 && registry.mayWatch(dir) && registry.totalWatches == 1);
    assert(registry.addWatch(&a, dir, IN_CREATE) == wdDir);                      // replaces mask
    assert(registry.addWatch(&a, dir, IN_DELETE | IN_MASK_ADD) == wdDir);        // adds
    assert(registry.addWatch(&a, dir, IN_DELETE | InotifyMaskCreate) == -17);    // EEXIST
    registry.notify(dir, IN_CLOSE_WRITE, 0, "resolv.conf");                      // masked out now
    registry.notify(dir, IN_CREATE, 0, "resolv.conf");
    registry.notify(dir, IN_CREATE, 0, "resolv.conf");                           // coalesced with tail
    registry.notify(dir, IN_DELETE | IN_ISDIR, 0, "sub");
    assert(a.events == 2 && a.bytes == 2 * 16 + 16 + 16 && wakes == 2);
    auto records = Drain(registry, a);
    assert(records.size() == 2);
    assert(records[0].wd == wdDir && records[0].mask == IN_CREATE && records[0].name == "resolv.conf");
    assert(records[1].mask == (IN_DELETE | IN_ISDIR) && records[1].name == "sub");

    // A second instance watching the same inode through another path (same
    // key) gets its own wd and its own copy; other backings never match.
    assert(registry.addWatch(&a, dir, IN_ALL_EVENTS) == wdDir);
    const int wdB = registry.addWatch(&b, dir, IN_MOVED_FROM | IN_MOVED_TO | IN_ONESHOT);
    assert(wdB == 1);
    const int wdFile = registry.addWatch(&a, file, IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_CLOSE_WRITE);
    assert(wdFile == 2);
    registry.notify(other, IN_MODIFY);
    assert(!a.events && !b.events);
    registry.notify(dir, IN_MOVED_FROM, 77, "old");
    registry.notify(dir, IN_MOVED_TO, 77, "new");
    records = Drain(registry, b);
    // ONESHOT: the first event removes the watch (IN_IGNORED follows it).
    assert(records.size() == 2 && records[0].mask == IN_MOVED_FROM && records[0].cookie == 77 && records[0].name == "old");
    assert(records[1].wd == wdB && records[1].mask == IN_IGNORED && records[1].name.empty());
    records = Drain(registry, a);
    assert(records.size() == 2 && records[1].mask == IN_MOVED_TO && records[1].cookie == 77 && records[1].name == "new");

    // Short reads: EINVAL when the first record does not fit, else whole records only.
    registry.notify(dir, IN_CREATE, 0, "a-long-entry-name");
    registry.notify(file, IN_MODIFY);
    uint8_t small[64];
    assert(registry.read(&a, small, 16) == -22);
    assert(registry.read(&a, small, 48) == 48 && a.events == 1 && a.bytes == 16);
    assert(registry.read(&a, small, 16) == 16 && !a.events && !a.head && !a.tail);

    // Removal: rm_watch queues IN_IGNORED; unknown wd is EINVAL.
    assert(registry.removeWatch(&a, 99) == -22);
    assert(registry.removeWatch(&a, wdDir) == 0);
    records = Drain(registry, a);
    assert(records.size() == 1 && records[0].wd == wdDir && records[0].mask == IN_IGNORED);
    // Cyclic wd allocation does not immediately reuse a removed descriptor.
    const int wdAgain = registry.addWatch(&a, dir, IN_CREATE);
    assert(wdAgain == 3);

    // The last link goes: IN_DELETE_SELF then IN_IGNORED, and the key is free.
    registry.removeKey(file, IN_DELETE_SELF);
    records = Drain(registry, a);
    assert(records.size() == 2 && records[0].wd == wdFile && records[0].mask == IN_DELETE_SELF);
    assert(records[1].wd == wdFile && records[1].mask == IN_IGNORED);
    registry.notify(file, IN_MODIFY);
    assert(!a.events);

    // Unmount: IN_UNMOUNT then IN_IGNORED, regardless of the watch mask.
    const int wdOther = registry.addWatch(&b, other, IN_MODIFY);
    registry.unmount(&backingB);
    records = Drain(registry, b);
    assert(records.size() == 2 && records[0].wd == wdOther && records[0].mask == IN_UNMOUNT);
    assert(records[1].mask == IN_IGNORED && !registry.mayWatch(other));

    // Overflow: max_queued_events records, then one IN_Q_OVERFLOW (wd -1).
    registry.maxQueued = 8;
    char name[16];
    for (int i = 0; i < 20; ++i) { snprintf(name, sizeof(name), "f%d", i); registry.notify(dir, IN_CREATE, 0, name); }
    assert(a.events == 9);
    records = Drain(registry, a);
    assert(records.size() == 9 && records[7].name == "f7" && records[8].wd == -1 && records[8].mask == IN_Q_OVERFLOW);
    // Allocation failure reports overflow rather than losing silently.
    g_failAfter = 0;
    registry.notify(dir, IN_CREATE, 0, "lost");
    g_failAfter = -1;
    records = Drain(registry, a);
    assert(records.size() == 1 && records[0].mask == IN_Q_OVERFLOW);
    registry.maxQueued = InotifyMaxQueuedEvents;

    // Per-user limits: ENOSPC for watches, EMFILE for instances.
    registry.maxUserWatches = 3;
    const InotifyKey k1{&backingA, &opsTag, 100}, k2{&backingA, &opsTag, 101}, k3{&backingA, &opsTag, 102};
    assert(registry.addWatch(&a, k1, IN_OPEN) > 0 && registry.addWatch(&a, k2, IN_OPEN) > 0);
    assert(registry.addWatch(&a, k3, IN_OPEN) == -28);
    registry.maxUserWatches = InotifyMaxUserWatches;
    registry.maxUserInstances = 2;
    assert(registry.acquireInstance(1000) == -24 && registry.acquireInstance(0) == 0);

    // Final close discards watches and events without IN_IGNORED.
    registry.notify(k1, IN_OPEN);
    registry.releaseInstance(&a);
    registry.releaseInstance(&b);
    assert(!registry.totalWatches && !registry.mayWatch(dir) && !registry.mayWatch(k1));
    assert(g_live.empty());
    // GLib's GFileMonitor mask includes the output-only IN_UNMOUNT (0x1002fce); Linux accepts it.
    {
        InotifyRegistry glib;
        InotifyInstance g;
        g.uid = 1000;
        assert(!glib.acquireInstance(1000));
        assert(glib.addWatch(&g, dir, 0x1002fce) > 0);
        assert(glib.addWatch(&g, dir, IN_UNMOUNT) > 0);   // output-only bit alone is accepted too
        glib.releaseInstance(&g);
    }
    puts("inotify core checks passed");
    return 0;
}
