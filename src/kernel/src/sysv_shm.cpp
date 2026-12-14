// sysv_shm.cpp -- System V shared memory segments (shmget/shmat/shmdt/shmctl).
//
// A segment owns a memfd-style sparse backing (MemFdData); shmat maps it like
// mmap(MAP_SHARED) of a memfd. Each attachment gets its own mapping backing
// whose final release (shmdt, munmap of the whole range, exec or exit; fork
// shares the descriptor) decrements shm_nattch. As on Linux, IPC_RMID only
// hides the key: a removed segment stays attachable by id until its last
// attachment goes. MIT-SHM clients (Mesa's swrast, Xlib/XCB users) rely on
// that: they attach, IPC_RMID, then ask the X server to attach by id.
//
// Lock order: shmLock is a leaf. No allocation, user copy, mapping call or
// memfd unref while it is held.

#include "sysv_shm.h"
#include "process.h"
#include "process_namespaces.h"
#include "process_user_namespace.h"
#include "scheduler.h"
#include "spinlock.h"
#include "string.h"
#include "rtc.h"
#include "memory/heap.h"
#include "memory/user_mapping.h"
#include "syscall_memfd.h"
#include "syscall_memory.h"
#include "syscall_internal.h"

namespace brook {
namespace {
constexpr unsigned ShmMaxSegments=4096;
constexpr uint64_t ShmMaxBytes=uint64_t{4}<<30;
constexpr uint32_t ShmDestroyMode=01000;
constexpr int IpcCreate=01000, IpcExclusive=02000;
constexpr int ShmReadOnly=010000, ShmRound=020000, ShmRemap=040000, ShmExecute=0100000;

struct ShmSegment {
    ShmSegment* next;
    const IpcNamespace* scope; // nullptr is the initial namespace
    int id;
    bool destroyed;
    bool orphaned;             // its namespace is gone: never found by id or key
    MemFdData* memory;         // the table's reference
    SysvShmDs ds;
};
IrqSpinLock shmLock{};
ShmSegment* shmSegments=nullptr;
unsigned shmCount=0;
uint32_t shmNextId=1;

struct ShmCredentials {
    uint32_t uid,gid;bool privileged;
    const IpcNamespace* scope;
    SupplementaryGroups* groups;
    explicit ShmCredentials(Process* p):uid(p->euid),gid(p->egid),scope(ProcessIpcScope(p)),groups(ProcessGroupsAcquire(p))
    {
        privileged=ProcessCapable(p,ProcessIpcOwner(scope),CapSysAdmin);
    }
    ~ShmCredentials(){ProcessGroupsRelease(groups);}
    ShmCredentials(const ShmCredentials&)=delete;
    ShmCredentials& operator=(const ShmCredentials&)=delete;
    bool member(uint32_t g) const {
        if(g==gid)return true;
        if(groups)for(unsigned i=0;i<groups->count;++i)if(groups->ids[i]==g)return true;
        return false;
    }
    bool permitted(const ShmSegment* s,unsigned request) const {
        if(privileged)return true;
        const auto& p=s->ds.permission;
        unsigned bits=p.mode;
        if(uid==p.uid || uid==p.cuid)bits>>=6;
        else if(member(p.gid)||member(p.cgid))bits>>=3;
        return (bits&request)==request;
    }
    bool owner(const ShmSegment* s) const {
        return privileged || uid==s->ds.permission.uid || uid==s->ds.permission.cuid;
    }
};
ShmSegment* ShmLookup(const IpcNamespace* scope,int id) {
    for(auto* s=shmSegments;s;s=s->next)if(s->id==id && s->scope==scope && !s->orphaned)return s;
    return nullptr;
}
ShmSegment* ShmKey(const IpcNamespace* scope,int32_t key) {
    if(!key)return nullptr;
    for(auto* s=shmSegments;s;s=s->next)if(s->scope==scope && !s->orphaned && !s->destroyed && s->ds.permission.key==key)return s;
    return nullptr;
}
// Unlink under shmLock; the caller frees outside it.
void ShmUnlink(ShmSegment* s) {
    ShmSegment** link=&shmSegments;
    while(*link!=s)link=&(*link)->next;
    *link=s->next;--shmCount;
}
void ShmFree(ShmSegment* s) {
    if(!s)return;
    MemFdUnref(s->memory);
    kfree(s);
}
uint64_t ShmPages(uint64_t bytes){return (bytes+4095)/4096;}
int32_t ShmCurrentPid() {
    Process* p=ProcessCurrent();
    return p?int32_t(p->tgid):0;
}

// Final release of one attachment's mapping backing.
void ShmReleaseMapping(void* object) {
    auto* memory=static_cast<MemFdData*>(object);
    ShmSegment* retired=nullptr;
    const int32_t pid=ShmCurrentPid();
    auto f=IrqSpinLockAcquire(&shmLock);
    for(auto* s=shmSegments;s;s=s->next)if(s->memory==memory) {
        if(s->ds.attachCount)--s->ds.attachCount;
        s->ds.detachTime=int64_t(RtcNow());
        if(pid)s->ds.lastPid=pid;
        if(s->destroyed && !s->ds.attachCount){ShmUnlink(s);retired=s;}
        break;
    }
    IrqSpinLockRelease(&shmLock,f);
    ShmFree(retired);
    MemFdReleaseMapping(memory);
}

// Undo an attach that never got a mapping backing: the attach count and the
// memory reference taken by SysvShmAttach.
void ShmUndoAttach(MemFdData* memory) {
    ShmSegment* retired=nullptr;
    auto f=IrqSpinLockAcquire(&shmLock);
    for(auto* s=shmSegments;s;s=s->next)if(s->memory==memory) {
        if(s->ds.attachCount)--s->ds.attachCount;
        if(s->destroyed && !s->ds.attachCount){ShmUnlink(s);retired=s;}
        break;
    }
    IrqSpinLockRelease(&shmLock,f);
    ShmFree(retired);MemFdUnref(memory);
}

struct ShmOperationRegion {
    Process* p;
    explicit ShmOperationRegion(Process* process):p(process){SchedulerKernelRegionEnter(p);}
    ~ShmOperationRegion(){SchedulerKernelRegionLeave(p);}
};
MemFdData* ShmNewMemory(uint64_t size) {
    auto* memory=static_cast<MemFdData*>(kmalloc(sizeof(MemFdData)));
    if(!memory)return nullptr;
    memset(memory,0,sizeof(*memory));
    memory->inode=NextMemFdInode();
    if(!memory->inode){kfree(memory);return nullptr;}
    memory->refCount=1;memory->seals={};
    const uint64_t bytes=ShmPages(size)*4096;
    if(!MemFdGrow(memory,bytes)){MemFdUnref(memory);return nullptr;}
    memory->size=bytes;
    return memory;
}
} // namespace

int SysvShmGet(Process* p,int32_t key,uint64_t size,int flags) {
    if(!p)return -22;
    if(size>ShmMaxBytes)return -22;
    ShmOperationRegion region(p);ShmCredentials credentials(p);
    ShmSegment* candidate=nullptr;
    for(;;) {
        auto f=IrqSpinLockAcquire(&shmLock);
        auto* s=ShmKey(credentials.scope,key);
        int result=0;
        if(s) {
            if((flags&IpcCreate)&&(flags&IpcExclusive))result=-17;
            else if(size>s->ds.segmentSize)result=-22;
            else if(!credentials.permitted(s,((flags>>6)|(flags>>3)|flags)&7))result=-13;
            else result=s->id;
        } else if(key && !(flags&IpcCreate))result=-2;
        else if(!size)result=-22;
        else if(shmCount>=ShmMaxSegments || shmNextId>0x7fffffffU)result=-28;
        else if(candidate) {
            candidate->id=int(shmNextId++);
            candidate->scope=credentials.scope;
            candidate->ds.permission={key,credentials.uid,credentials.gid,credentials.uid,credentials.gid,
                                      uint32_t(flags&0777),0,0,0,{0,0}};
            candidate->ds.segmentSize=size;
            candidate->ds.changeTime=int64_t(RtcNow());
            candidate->ds.creatorPid=int32_t(p->tgid);
            candidate->next=shmSegments;shmSegments=candidate;++shmCount;
            result=candidate->id;candidate=nullptr;
        }
        IrqSpinLockRelease(&shmLock,f);
        if(result){ShmFree(candidate);return result;}
        candidate=static_cast<ShmSegment*>(kmalloc(sizeof(ShmSegment)));
        if(!candidate)return -12;
        *candidate={};
        candidate->memory=ShmNewMemory(size);
        if(!candidate->memory){kfree(candidate);return -12;}
    }
}

int64_t SysvShmAttach(Process* p,int id,uint64_t address,int flags) {
    if(!p || !p->addressSpace)return -22;
    if(address&4095) {
        if(!(flags&ShmRound))return -22;
        address&=~uint64_t{4095};
    }
    constexpr uint64_t userEnd=0x0000800000000000ULL;
    if((flags&ShmRemap) && !address)return -22;
    const bool readOnly=(flags&ShmReadOnly)!=0;
    MemFdData* memory=nullptr;uint64_t length=0;
    {
        ShmOperationRegion region(p);ShmCredentials credentials(p);
        auto f=IrqSpinLockAcquire(&shmLock);
        auto* s=ShmLookup(credentials.scope,id);
        int result=0;
        if(!s)result=-22;
        else if(!credentials.permitted(s,readOnly?4:6) || ((flags&ShmExecute) && !credentials.permitted(s,1)))result=-13;
        else {
            memory=s->memory;MemFdRef(memory);
            length=ShmPages(s->ds.segmentSize)*4096;
            // Counted now so a concurrent IPC_RMID keeps the identifier until
            // this attachment's backing is released (or setup fails below).
            ++s->ds.attachCount;
            s->ds.attachTime=int64_t(RtcNow());s->ds.lastPid=int32_t(p->tgid);
        }
        IrqSpinLockRelease(&shmLock,f);
        if(result)return result;
    }
    if(address && (address>=userEnd || length>userEnd-address)){ShmUndoAttach(memory);return -22;}
    const uint32_t protection=(readOnly?1u:3u)|((flags&ShmExecute)?4u:0u);
    uint32_t maximum=readOnly?5u:7u;
    MfdLock(memory);
    const int admitted=MemFdAdmitMapping(memory->seals,true,protection,&maximum);
    MfdUnlock(memory);
    if(admitted){ShmUndoAttach(memory);return admitted<0?admitted:-22;}
    KernelOperationGuard protectedOperation(p);
    MappingBackingGuard backing;
    backing.value=MappingBackingCreate(memory,ShmReleaseMapping);
    if(!backing.value){ShmReleaseMapping(memory);return -12;}
    UserMappingRequest request{};
    request.hint=address;request.length=length;
    request.fixed=address!=0;request.noReplace=address!=0 && !(flags&ShmRemap);
    request.range={0,length,0,0,nullptr,protection,maximum,MappingKind::MemFd,
                   MappingSharing::Shared,MappingLeafOwnership::Borrowed};
    request.range.backing=backing.value;
    const int64_t mapped=UserMappingCreate(p,p->addressSpace,request);
    // Linux reports an occupied address without SHM_REMAP as EINVAL.
    return mapped==-17 && request.noReplace ? -22 : mapped;
}

int64_t SysvShmDetach(Process* p,uint64_t address) {
    if(!p || !p->addressSpace || (address&4095))return -22;
    KernelOperationGuard protectedOperation(p);
    return UserMappingDetachAt(p,p->addressSpace,address,ShmReleaseMapping);
}

int SysvShmControl(Process* p,int id,int command,SysvShmDs* ds,SysvShmInfo* info,SysvShmUsage* usage) {
    if(!p)return -22;
    command&=~0x100; // IPC_64 is redundant in the native x86-64 ABI.
    ShmOperationRegion region(p);ShmCredentials credentials(p);
    if(command==3 || command==14) { // IPC_INFO, SHM_INFO
        auto f=IrqSpinLockAcquire(&shmLock);
        int highest=0,index=0,used=0;uint64_t pages=0;
        for(auto* s=shmSegments;s;s=s->next)if(s->scope==credentials.scope && !s->orphaned) {
            highest=index++;++used;pages+=ShmPages(s->ds.segmentSize);
        }
        IrqSpinLockRelease(&shmLock,f);
        if(command==3) {
            if(!info)return -14;
            *info={ShmMaxBytes,1,ShmMaxSegments,ShmMaxSegments,ShmPages(ShmMaxBytes)*ShmMaxSegments,{0,0,0,0}};
        } else {
            if(!usage)return -14;
            *usage={used,0,pages,pages,0,0,0};
        }
        return highest;
    }
    ShmSegment* retired=nullptr;
    auto f=IrqSpinLockAcquire(&shmLock);
    ShmSegment* s=nullptr;
    if(command==13 || command==15) { // SHM_STAT, SHM_STAT_ANY: id is a table index
        int index=0;
        for(auto* c=shmSegments;c;c=c->next)if(c->scope==credentials.scope && !c->orphaned && index++==id){s=c;break;}
    } else s=ShmLookup(credentials.scope,id);
    int result=0;
    if(!s)result=-22;
    else if(command==0 || command==1) { // IPC_RMID, IPC_SET
        if(!credentials.owner(s))result=-1;
        else if(command==0) {
            if(!s->destroyed) {
                s->destroyed=true;
                s->ds.permission.key=0;
                s->ds.permission.mode|=ShmDestroyMode;
            }
            if(!s->ds.attachCount){ShmUnlink(s);retired=s;}
        } else if(!ds)result=-14;
        else if(ds->permission.uid==~uint32_t{0} || ds->permission.gid==~uint32_t{0})result=-22;
        else {
            s->ds.permission.uid=ds->permission.uid;s->ds.permission.gid=ds->permission.gid;
            s->ds.permission.mode=(s->ds.permission.mode&~0777u)|(ds->permission.mode&0777);
            s->ds.changeTime=int64_t(RtcNow());
        }
    } else if(command==11 || command==12) { // SHM_LOCK, SHM_UNLOCK: never swapped
        if(!credentials.owner(s))result=-1;
    } else if(command==2 || command==13 || command==15) {
        if(command!=15 && !credentials.permitted(s,4))result=-13;
        else if(!ds)result=-14;
        else {
            *ds=s->ds;
            if(command!=2)result=s->id;
        }
    } else result=-22;
    IrqSpinLockRelease(&shmLock,f);
    ShmFree(retired);
    return result;
}

void SysvShmRetireNamespace(const IpcNamespace* scope) {
    if(!scope)return;
    for(;;) {
        ShmSegment* retired=nullptr;
        auto f=IrqSpinLockAcquire(&shmLock);
        for(auto* s=shmSegments;s;s=s->next)if(s->scope==scope && !s->orphaned) {
            s->destroyed=true;s->orphaned=true;s->ds.permission.key=0;
            s->ds.permission.mode|=ShmDestroyMode;
            if(!s->ds.attachCount){ShmUnlink(s);retired=s;break;}
        }
        IrqSpinLockRelease(&shmLock,f);
        if(!retired)return;
        ShmFree(retired);
    }
}

} // namespace brook
