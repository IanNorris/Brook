#include <cassert>
#include <cstdint>
#include <initializer_list>
#include "../../kernel/src/fd_table.h"

namespace brook {
struct VnodeStat {
    uint64_t size=0, ino=0, blocks=0, rdev=0, dev=1;
    uint32_t nlink=1;
    uint16_t mode=0;
    bool exactDescriptorMetadata=false;
};
struct Process {
    uint32_t tgid=1; bool isThread=false;
    uint64_t incarnation=1, leaderIncarnation=1;
    FdEntry* fds=nullptr; SpinLock lock{}, replacementLock{};
    SpinLock* selected=&lock;
};
static Process* current;
static Process* target;
static unsigned refs, guards;
static bool reuseOnStat;
static Process* ProcessCurrent() { return current; }
static SpinLock* ProcessFdLock(Process* p) { return p->selected; }
struct ProcessOperationGuard {
    explicit ProcessOperationGuard(Process*) { ++guards; }
    ~ProcessOperationGuard() { --guards; }
};
static void MemFdHandleRef(void* handle) {
    assert(handle == reinterpret_cast<void*>(1));
    assert(!SpinLockTryAcquire(&target->lock)); ++refs;
}
static void MemFdHandleStat(void* handle, VnodeStat* out) {
    assert(handle == reinterpret_cast<void*>(1) && refs == 1 && guards == 1);
    assert(SpinLockTryAcquire(&target->lock));
    if (reuseOnStat) {
        target->fds[7].type = FdType::Pipe;
        target->fds[7].handle = nullptr;
        target->selected = &target->replacementLock;
    }
    SpinLockRelease(&target->lock);
    *out = {}; out->size = 8193; out->ino = 17; out->exactDescriptorMetadata = true;
}
static void MemFdHandleUnref(void* handle) {
    assert(handle == reinterpret_cast<void*>(1) && refs == 1 && guards == 1);
    assert(SpinLockTryAcquire(&target->lock)); SpinLockRelease(&target->lock); --refs;
}
// Fixed MAX_FDS-slot table: what ProcessFdSlot gives a task
// that never grew past its first chunk.
static FdEntry* ProcessFdSlot(const Process* p, uint32_t fd) { return p->fds && fd < MAX_FDS ? &p->fds[fd] : nullptr; }
#include "../../kernel/src/process_anonymous_metadata.inc"
}

int main() {
    using namespace brook;
    FdEntry fds[MAX_FDS]{}; Process actor, other;
    current=&actor; target=&other; other.fds=fds;
    VnodeStat st{};
    assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==-2);
    fds[7].type=FdType::MemFd; fds[7].handle=reinterpret_cast<void*>(1);
    fds[7].closing=1; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==-2);
    fds[7].closing=0; other.incarnation=2;
    assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==-13 && refs==0);
    other.incarnation=1; reuseOnStat=true;
    assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1);
    assert(st.ino==17 && st.size==8193 && refs==0 && guards==0);
    assert(SpinLockTryAcquire(&other.lock)); SpinLockRelease(&other.lock);
    assert(SpinLockTryAcquire(&other.replacementLock)); SpinLockRelease(&other.replacementLock);
    fds[7].flags=0; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1 && st.mode==0010666);
    fds[7].flags=4; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1 && st.mode==0020666 && st.rdev==0x8800);
    // DRM render nodes (Chromium's sandbox fstatat()s each /proc/self/fd entry)
    fds[7].type=FdType::DevNvDri; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1 && st.mode==0020666 && st.rdev==0xE282);
    fds[7].type=FdType::DevIntelDri; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1 && st.rdev==0xE281);
    fds[7].type=FdType::DevDri; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==1 && st.rdev==0xE280);
    fds[7].type=FdType::SyntheticMem; assert(ProcessReadAnonymousFdMetadata(&actor,&other,7,&st)==0);
    for (uint32_t fd : {1u, 2u, 9u}) {
        fds[fd].type = FdType::Vnode;
        assert(ProcessReadAnonymousFdMetadata(&actor, &other, fd, &st) == 1);
        assert(st.exactDescriptorMetadata && st.mode == 0020666 && st.rdev == 0x0400);
        assert(st.dev == 0 && st.nlink == 0 && st.ino == 0);
    }
    other.incarnation = 2;
    assert(ProcessReadAnonymousFdMetadata(&actor, &other, 1, &st) == -13);
    other.incarnation = 1;
    fds[1].closing = 1;
    assert(ProcessReadAnonymousFdMetadata(&actor, &other, 1, &st) == -2);
    fds[1].closing = 0;
    fds[1].handle = reinterpret_cast<void*>(1);
    assert(ProcessReadAnonymousFdMetadata(&actor, &other, 1, &st) == 0);
    assert(SpinLockTryAcquire(&other.replacementLock)); SpinLockRelease(&other.replacementLock);
    return 0;
}
