#include "file_object.h"
#include "physical_memory.h"
#include "virtual_memory.h"
#include "heap.h"
#include "vfs.h"
#include "device.h"
#include "string.h"
#include "panic.h"
#include "spinlock.h"
#include "user_copy.h"
#ifndef BROOK_HOST_TEST
#include "fatfs_vfs.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#endif

namespace brook {
#ifdef BROOK_HOST_USER_COPY_TEST
bool FileObjectHostUserPointer(const void*);
#endif
struct FileObjectPage {
    uint64_t index;
    PhysicalAddress physical;
    FileObjectPage* next;
    bool writeExposed;
    void* backingToken;
};
namespace {
IrqSpinLock writebackLock;
FileObject* writebackObjects;
void DropVnode(Vnode* vnode) {
    if(!vnode)return;
    uint32_t previous=__atomic_fetch_sub(&vnode->refCount,1,__ATOMIC_ACQ_REL);
    if(!previous)KernelPanic("file object: vnode ref underflow");
    if(previous==1)VfsClose(vnode);
}
struct Operation {
#ifndef BROOK_HOST_TEST
    Process* actor=ProcessCurrent();
    Operation() { if(actor) SchedulerKernelRegionEnter(actor); }
    ~Operation() { if(actor) SchedulerKernelRegionLeave(actor); }
#endif
};
struct Gate {
    FileObject* object;
    explicit Gate(FileObject* value):object(value) { KMutexLock(&object->gate); }
    ~Gate() { KMutexUnlock(&object->gate); }
};
struct OffsetGate {
    FileObject* object;
    explicit OffsetGate(FileObject* value):object(value) { KMutexLock(&object->ioOffsetGate); }
    ~OffsetGate() { KMutexUnlock(&object->ioOffsetGate); }
};
void RequireGate(FileObject* object) {
#ifndef BROOK_HOST_TEST
    if(!object->gate.locked || object->gate.owner!=ProcessCurrent())
        KernelPanic("file object: inode gate not owned");
#else
    (void)object;
#endif
}
struct PageBuckets {
    FileObjectPage** first;
    uint64_t count;
    FileObjectPage** begin() const { return first; }
    FileObjectPage** end() const { return first+count; }
};
PageBuckets Buckets(FileObject* object) { return {object->pages,object->pageBucketCount}; }
uint64_t PageBucket(uint64_t index,uint64_t count) {
    index=(index^(index>>30))*0xbf58476d1ce4e5b9ULL;
    index=(index^(index>>27))*0x94d049bb133111ebULL;
    return (index^(index>>31))&(count-1);
}
void InsertPage(FileObject* object,FileObjectPage* page) {
    const uint64_t count=object->pageBucketCount;
    if(object->residentPages>=count && count<=~uint64_t{0}/(2*sizeof(FileObjectPage*))) {
        const uint64_t largerCount=count*2;
        auto** larger=static_cast<FileObjectPage**>(kmalloc(largerCount*sizeof(*object->pages)));
        if(larger) {
            memset(larger,0,largerCount*sizeof(*larger));
            for(auto* old:Buckets(object))while(old) {
                auto* next=old->next;
                auto& destination=larger[PageBucket(old->index,largerCount)];
                old->next=destination;destination=old;old=next;
            }
            if(object->pages!=object->inlinePages)kfree(object->pages);
            object->pages=larger;object->pageBucketCount=largerCount;
        }
    }
    auto& bucket=object->pages[PageBucket(page->index,object->pageBucketCount)];
    page->next=bucket;bucket=page;++object->residentPages;
}
FileObjectPage* Find(FileObject* object,uint64_t index) {
    for(auto* page=object->pages[PageBucket(index,object->pageBucketCount)];page;page=page->next)
        if(page->index==index) return page;
    return nullptr;
}
void Release(FileObject* object,FileObjectPage* page) {
    while(page) {
        auto* next=page->next;auto* token=page->backingToken;
        PmmUnrefPage(page->physical);kfree(page);
        if(token)object->releaseCoherentPage(token);
        if(object->releasePageBytes)object->releasePageBytes(object->pageBudgetContext,
            (object->pinCoherentPage?0:4096)+sizeof(FileObjectPage));
        page=next;
    }
}
void ClearPages(FileObject* object) {
    for(auto* bucket:Buckets(object))Release(object,bucket);
    if(object->pages!=object->inlinePages)kfree(object->pages);
    object->pages=object->inlinePages;
    object->pageBucketCount=FileObject::InlinePageBuckets;object->residentPages=0;
    for(auto& bucket:object->inlinePages)bucket=nullptr;
}
void Overlay(FileObject* object,uint64_t offset,void* buffer,uint64_t length,bool write) {
    auto* bytes=static_cast<uint8_t*>(buffer);
    while(length) {
        uint64_t count=4096-(offset&4095);if(count>length)count=length;
        if(auto* page=Find(object,offset/4096)) {
            auto* resident=reinterpret_cast<uint8_t*>(PhysToVirt(page->physical).raw())+(offset&4095);
            if(write)memcpy(resident,bytes,count);else memcpy(bytes,resident,count);
        }
        offset+=count;bytes+=count;length-=count;
    }
}
void ZeroResidentGap(FileObject* object,uint64_t begin,uint64_t end) {
    for(auto* bucket:Buckets(object))for(auto* page=bucket;page;page=page->next) {
        const uint64_t offset=page->index*4096;
        if(offset>=end || (offset<begin && begin-offset>=4096))continue;
        const uint64_t left=begin>offset?begin-offset:0;
        const uint64_t right=end-offset<4096?end-offset:4096;
        memset(reinterpret_cast<uint8_t*>(PhysToVirt(page->physical).raw())+left,0,right-left);
    }
}
bool UserPointer(const void* pointer) {
#ifdef BROOK_HOST_USER_COPY_TEST
    return FileObjectHostUserPointer(pointer);
#elif defined(BROOK_HOST_TEST)
    (void)pointer;return false;
#else
    return reinterpret_cast<uint64_t>(pointer)<0x0000800000000000ULL;
#endif
}
uint64_t CopyOut(void* destination,const void* source,uint64_t length) {
#if !defined(BROOK_HOST_TEST) || defined(BROOK_HOST_USER_COPY_TEST)
    return CopyToUserBytes(reinterpret_cast<uint64_t>(destination),source,length);
#else
    memcpy(destination,source,length);return length;
#endif
}
uint64_t CopyIn(void* destination,const void* source,uint64_t length) {
#if !defined(BROOK_HOST_TEST) || defined(BROOK_HOST_USER_COPY_TEST)
    return CopyFromUserBytes(destination,reinterpret_cast<uint64_t>(source),length);
#else
    memcpy(destination,source,length);return length;
#endif
}
int ReadResident(FileObject* object,Vnode* vnode,void* buffer,uint64_t length,uint64_t* offset,
                 uint64_t physical=0,bool* retain=nullptr,UsbReadSource source=UsbReadSource::File) {
    Gate held(object);const uint64_t begin=*offset;
    if(!length)return 0;
    if(object->mappingError)return object->mappingError;
    const int result=object->readOwned?
        object->readOwned(vnode,buffer,length,offset,physical,retain,source):
        vnode->ops->read(vnode,buffer,length,offset);
    if(retain && *retain)return -5;
    if(result>0 && !object->pinCoherentPage)Overlay(object,begin,buffer,static_cast<uint64_t>(result),false);
    return result;
}
int WriteLocked(FileObject* object,Vnode* vnode,const void* buffer,uint64_t length,uint64_t* offset) {
    if(!length)return 0;
    if(object->mappingError)return object->mappingError;
    const uint64_t begin=*offset;
    if(length>~uint64_t{0}-begin)return -22;
    const bool resident=object->residentPages!=0;
    VnodeStat before{};
    if(resident) {
        const int error=vnode->ops->stat(vnode,&before);
        if(error)return error;
    }
    int result=vnode->ops->write(vnode,buffer,length,offset);
    if(result>0) {
        if(static_cast<uint64_t>(result)>length)return -5;
        // Stores into the old partial-page EOF tail are not valid file data.
        // A later extending pwrite must not turn them into file contents when
        // canonical pages overlay reads or are eventually written back.
        if(!object->pinCoherentPage && resident && begin+static_cast<uint64_t>(result)>before.size)
            ZeroResidentGap(object,before.size,begin+static_cast<uint64_t>(result));
        if(!object->pinCoherentPage)Overlay(object,begin,const_cast<void*>(buffer),static_cast<uint64_t>(result),true);
        ++object->generation;
    }
    return result;
}
int WriteResident(FileObject* object,Vnode* vnode,const void* buffer,uint64_t length,uint64_t* offset) {
    Gate held(object);return WriteLocked(object,vnode,buffer,length,offset);
}
}
void FileObjectInit(FileObject* object) {
    static uint64_t nextIdentity;
    object->recordLocks.lock.next=object->recordLocks.lock.serving=0;
    object->recordLocks.head=nullptr;
    object->recordLocks.waiters=nullptr;
    object->flockLocks.lock.next=object->flockLocks.lock.serving=0;
    object->flockLocks.head=nullptr;
    object->flockLocks.waiters=nullptr;
    KMutexInit(&object->gate);KMutexInit(&object->ioOffsetGate);object->generation=1;
    object->mappingError=0;object->privateValidPrefix=~uint64_t{0};
    uint64_t previous=__atomic_load_n(&nextIdentity,__ATOMIC_RELAXED);
    for(;;) {
        if(previous>=((uint64_t{1}<<62)-1))KernelPanic("file object: ordering identity exhausted");
        if(__atomic_compare_exchange_n(&nextIdentity,&previous,previous+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))break;
    }
    object->orderId=previous+1;
    object->mappings=nullptr;
    object->mappingRegistrations=0;object->writebackVnode=nullptr;object->writebackNext=nullptr;
    object->pageBudgetContext=nullptr;object->reservePageBytes=nullptr;object->releasePageBytes=nullptr;
    object->prepareBackingPage=nullptr;object->pinCoherentPage=nullptr;
    object->readBurst=64*1024;object->writeBurst=64*1024;object->readOwned=nullptr;
    object->releaseCoherentPage=nullptr;object->flushCoherent=nullptr;
    object->growMappedBacking=nullptr;
    object->pages=object->inlinePages;
    object->pageBucketCount=FileObject::InlinePageBuckets;object->residentPages=0;
    for(auto& bucket:object->inlinePages)bucket=nullptr;
}
void FileObjectDispose(FileObject* object) {
    if(object->recordLocks.head)KernelPanic("file object: disposing record locks");
    for(auto* node=object->flockLocks.head;node;) { auto* next=node->next;kfree(node);node=next; }
    object->flockLocks.head=nullptr;
    if(object->mappings || object->mappingRegistrations || object->writebackVnode)
        KernelPanic("file object: disposing retained inode");
    ClearPages(object);
}
static PhysicalAddress GetPageLocked(FileObject* object,Vnode* vnode,uint64_t index,bool load,int* error,bool* loaded,
                                     const VnodeStat* knownStat=nullptr) {
    if(error)*error=0;
    if(loaded)*loaded=false;
    if(object->mappingError) { if(error)*error=object->mappingError;return PhysicalAddress{}; }
    if(index>~uint64_t{0}/4096) { if(error)*error=-22;return PhysicalAddress{}; }
    if(auto* page=Find(object,index)) { PmmRefPage(page->physical);return page->physical; }
    if(!load)return PhysicalAddress{};
    VnodeStat stat{};int result=0;
    if(knownStat)stat=*knownStat;else result=vnode->ops->stat(vnode,&stat);
    if(result || index*4096>=stat.size) { if(error)*error=result?result:-6;return PhysicalAddress{}; }
    // Reserve and allocate the canonical page before materializing backend
    // storage. Under a full quota, a failed canonical allocation must not
    // leave an otherwise unused sparse backend page charged to the inode.
    const uint64_t charge=(object->pinCoherentPage?0:4096)+sizeof(FileObjectPage);
    if(object->reservePageBytes && !object->reservePageBytes(object->pageBudgetContext,charge)) {
        if(error)*error=-28;
        return PhysicalAddress{};
    }
    auto rollback=[&] {if(object->releasePageBytes)object->releasePageBytes(object->pageBudgetContext,charge);};
    auto* page=static_cast<FileObjectPage*>(kmalloc(sizeof(FileObjectPage)));
    if(!page) { rollback();if(error)*error=-12;return PhysicalAddress{}; }
    if(object->pinCoherentPage) {
        if(!object->releaseCoherentPage || !object->flushCoherent) {kfree(page);rollback();if(error)*error=-5;return PhysicalAddress{};}
        void* token=nullptr;int pinError=0;
        auto physical=object->pinCoherentPage(object->pageBudgetContext,index,&token,&pinError);
        if(!physical || !token) {if(physical)PmmUnrefPage(physical);if(token)object->releaseCoherentPage(token);
            kfree(page);rollback();if(error)*error=pinError?pinError:-5;return PhysicalAddress{};}
        *page={index,physical,nullptr,false,token};InsertPage(object,page);
        PmmRefPage(physical);if(loaded)*loaded=true;return physical;
    }
    auto physical=PmmAllocPageAccounted(MemTag::User,KernelPid,PmmOwner::FileCache);
    if(!physical) { kfree(page);rollback();if(error)*error=-12;return PhysicalAddress{}; }
    if(object->prepareBackingPage) {
        int prepared=object->prepareBackingPage(object->pageBudgetContext,index);
        if(prepared) {
            PmmUnrefPage(physical);kfree(page);rollback();
            if(error)*error=prepared;return PhysicalAddress{};
        }
    }
    auto* bytes=reinterpret_cast<void*>(PhysToVirt(physical).raw());memset(bytes,0,4096);
    uint64_t offset=index*4096;
    uint64_t required=stat.size-offset;if(required>4096)required=4096;
    uint64_t done=0;
    while(done<required) {
        if(object->readOwned)
            result=object->readOwned(vnode,static_cast<uint8_t*>(bytes)+done,required-done,&offset,0,nullptr,UsbReadSource::Fault);
        else result=vnode->ops->read(vnode,static_cast<uint8_t*>(bytes)+done,required-done,&offset);
        if(result<=0 || static_cast<uint64_t>(result)>required-done) {
            PmmUnrefPage(physical);kfree(page);rollback();
            if(error)*error=result<0?result:-5;
            return PhysicalAddress{};
        }
        done+=static_cast<uint64_t>(result);
    }
    // Loading is serialized by this inode's gate; no partially read page is
    // published and competing faults retain this same completed frame.
    *page={index,physical,nullptr,false,nullptr};InsertPage(object,page);
    PmmRefPage(physical);if(loaded)*loaded=true;return physical;
}
PhysicalAddress FileObjectGetPage(FileObject* object,Vnode* vnode,uint64_t index,bool load,int* error,bool* loaded) {
    [[maybe_unused]] Operation operation;
    Gate held(object);
    return GetPageLocked(object,vnode,index,load,error,loaded);
}
int FileObjectGetPages(FileObject* object,Vnode* vnode,uint64_t index,uint32_t count,
                       PhysicalAddress* pages,bool* loaded) {
    [[maybe_unused]] Operation operation;
    if(loaded)*loaded=false;
    if(!pages || !count || count>FILE_OBJECT_PAGE_BATCH)return -22;
    for(uint32_t i=0;i<count;++i)pages[i]=PhysicalAddress{};
    constexpr uint64_t maximumIndex=~uint64_t{0}/4096;
    if(index>maximumIndex || count-1>maximumIndex-index)return -22;
    Gate held(object);
    int error=0;
    pages[0]=GetPageLocked(object,vnode,index,true,&error,loaded);
    if(!pages[0])return error?error:-5;
    // Neighbors are optional cache hits: never load them and do not stop at
    // a hole. Every returned slot owns a separate caller reference.
    for(uint32_t i=1;i<count;++i)
        if(auto* page=Find(object,index+i)) {
            PmmRefPage(page->physical);pages[i]=page->physical;
        }
    return 0;
}
#ifndef BROOK_HOST_TEST
// Populate one bounded run starting at a fault. Stop at an existing canonical
// page and publish only fully read in-size pages. Owning each PMM reference
// separately lets the cache evict these frames through its normal path.
static int ReadAheadLocked(FileObject* object,Vnode* vnode,uint64_t first,
                           uint32_t capacity,uint64_t size) {
    if(object->mappingError || capacity<2 || !object->readOwned || object->reservePageBytes ||
       object->pinCoherentPage || object->prepareBackingPage || Find(object,first))return 0;
    uint32_t count=1;
    uint64_t offset=first*4096;
    const uint64_t remaining=size-offset;
    while(count<capacity && uint64_t(count)*4096<remaining && !Find(object,first+count))++count;
    if(count<2)return 0;

    const auto physical=PmmAllocPagesAccounted(count,MemTag::User,KernelPid,PmmOwner::FileCache);
    if(!physical)return 0;
    auto* buffer=reinterpret_cast<uint8_t*>(PhysToVirt(physical).raw());
    const uint64_t bytes=uint64_t(count)*4096;
    const uint64_t required=remaining<bytes?remaining:bytes;
    if(required<bytes)memset(buffer+required,0,bytes-required);
    bool retain=false;
    const int result=object->readOwned(vnode,buffer,required,&offset,physical.raw(),&retain,UsbReadSource::Fault);
    if(retain)return -5;
    uint32_t loaded=0;
    for(uint32_t i=0;i<count;++i) {
        const auto frame=physical+uint64_t(i)*4096;
        uint64_t needed=uint64_t(i+1)*4096;
        if(needed>required)needed=required;
        if(result>=0 && uint64_t(result)>=needed && loaded==i) {
            auto* page=static_cast<FileObjectPage*>(kmalloc(sizeof(FileObjectPage)));
            if(page) {
                const uint64_t index=first+i;
                *page={index,frame,nullptr,false,nullptr};
                InsertPage(object,page);
                ++loaded;
                continue;
            }
        }
        PmmUnrefPage(frame);
    }
    return loaded;
}
#endif

MappingFaultResult FileObjectFaultPages(FileObject* object,Vnode* vnode,uint64_t index,
                                       uint32_t capacity,PhysicalAddress* pages,bool* loaded,uint64_t mappedPages) {
    [[maybe_unused]] Operation operation;
    if(loaded)*loaded=false;
    if(!pages || !capacity || capacity>FILE_OBJECT_PAGE_BATCH)return MappingFaultResult::Unhandled;
    for(uint32_t i=0;i<capacity;++i)pages[i]=PhysicalAddress{};
    if(index>~uint64_t{0}/4096)return MappingFaultResult::EndOfFile;
    Gate held(object);
    auto failure=[&](MappingFaultResult result,int error,uint64_t size) {
#ifndef BROOK_HOST_TEST
        static uint32_t reports;
        if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<32)
            SerialPrintf("FILEFAULT pid=%u object=%lu index=%lu size=%lu error=%d result=%u quarantine=%d generation=%lu\n",
                ProcessCurrent()?ProcessCurrent()->pid:0,
                (unsigned long)object->orderId,(unsigned long)index,
                (unsigned long)size,error,(unsigned)result,object->mappingError,
                (unsigned long)object->generation);
#else
        (void)error;(void)size;
#endif
        return result;
    };
    if(object->mappingError)return failure(MappingFaultResult::IoError,object->mappingError,0);
    VnodeStat stat{};
    const int statResult=vnode->ops->stat(vnode,&stat);
    if(statResult)return failure(statResult==-12?MappingFaultResult::OutOfMemory:MappingFaultResult::IoError,statResult,0);
    if(index*4096>=stat.size)return failure(MappingFaultResult::EndOfFile,-6,stat.size);
#ifndef BROOK_HOST_TEST
    const uint64_t limit=object->readOwned && mappedPages>capacity?mappedPages:capacity;
    const uint32_t ahead=limit<64?uint32_t(limit):64;
    const int prefetched=ReadAheadLocked(object,vnode,index,ahead,stat.size);
    if(prefetched<0)return failure(prefetched==-12?MappingFaultResult::OutOfMemory:
        MappingFaultResult::IoError,prefetched,stat.size);
#else
    (void)mappedPages;
#endif
    int error=0;pages[0]=GetPageLocked(object,vnode,index,true,&error,loaded,&stat);
    if(!pages[0])return failure(error==-12?MappingFaultResult::OutOfMemory:
                       MappingFaultResult::IoError,error,stat.size);
#ifndef BROOK_HOST_TEST
    if(prefetched>0 && loaded)*loaded=true;
#endif
    for(uint32_t i=1;i<capacity;++i) {
        if(index+i>~uint64_t{0}/4096 || (index+i)*4096>=stat.size)break;
        if(auto* page=Find(object,index+i)) { PmmRefPage(page->physical);pages[i]=page->physical; }
    }
    return MappingFaultResult::Resolved;
}
int FileObjectRead(FileObject* object,Vnode* vnode,void* buffer,uint64_t length,uint64_t* offset) {
    return FileObjectReadTagged(object,vnode,buffer,length,offset,UsbReadSource::File);
}
int FileObjectReadTagged(FileObject* object,Vnode* vnode,void* buffer,uint64_t length,
                         uint64_t* offset,UsbReadSource source) {
    [[maybe_unused]] Operation operation;
    OffsetGate offsetHeld(object);
    if(!length || !UserPointer(buffer))return ReadResident(object,vnode,buffer,length,offset,0,nullptr,source);
    constexpr uint64_t usualBurst=64*1024;
    uint64_t capacity=length<usualBurst?length:usualBurst;
    PhysicalAddress physical{};
#ifndef BROOK_HOST_TEST
    uint32_t pages=0;
    if(object->readOwned && length>usualBurst) {
        const uint64_t requested=length<object->readBurst?length:object->readBurst;
        pages=(requested+4095)/4096;
        physical=PmmAllocPagesAccounted(pages,MemTag::KernelData,KernelPid,PmmOwner::FsBuffers);
        if(physical)capacity=requested;
    }
#endif
    auto* bounce=physical?reinterpret_cast<uint8_t*>(PhysToVirt(physical).raw()):
        static_cast<uint8_t*>(kmalloc(capacity));
    if(!bounce)return -12;
    bool retain=false;
    uint64_t done=0;int result=0;
    while(done<length) {
        uint64_t count=length-done;if(count>capacity)count=capacity;
        uint64_t position=*offset;
        result=ReadResident(object,vnode,bounce,count,&position,physical.raw(),&retain,source);
        if(result<=0)break;
        // Copyout may fault/CoW. The file gate and filesystem locks are gone.
        const uint64_t copied=CopyOut(static_cast<uint8_t*>(buffer)+done,bounce,static_cast<uint64_t>(result));
        *offset+=copied;done+=copied;
        if(copied<static_cast<uint64_t>(result)) { result=-14;break; }
        if(static_cast<uint64_t>(result)<count)break;
    }
#ifndef BROOK_HOST_TEST
    if(physical) {
        if(!retain)for(uint32_t i=0;i<pages;++i)PmmUnrefPage(physical+uint64_t(i)*4096);
    } else
#endif
        kfree(bounce);
    return done?static_cast<int>(done):result;
}
int FileObjectWrite(FileObject* object,Vnode* vnode,const void* buffer,uint64_t length,uint64_t* offset) {
    [[maybe_unused]] Operation operation;
    OffsetGate offsetHeld(object);
    if(!length || !UserPointer(buffer))return WriteResident(object,vnode,buffer,length,offset);
    // Stage writeBurst bytes per backend call (1 MiB for ext2 on cryptvol, so
    // one append transaction per call). Bursts above 64 KiB come from the
    // PMM like FileObjectRead's; if that fails, 64 KiB heap staging is used.
    constexpr uint64_t usualBurst=64*1024;
    const uint64_t burst=object->writeBurst>usualBurst && object->writeBurst<=1024*1024?object->writeBurst:usualBurst;
    uint64_t capacity=length<usualBurst?length:usualBurst;
    uint8_t* bounce=nullptr;
#ifndef BROOK_HOST_TEST
    PhysicalAddress physical{};uint32_t pages=0;
    if(length>usualBurst && burst>usualBurst) {
        const uint64_t requested=length<burst?length:burst;
        pages=static_cast<uint32_t>((requested+4095)/4096);
        physical=PmmAllocPagesAccounted(pages,MemTag::KernelData,KernelPid,PmmOwner::FsBuffers);
        if(physical) { capacity=requested;bounce=reinterpret_cast<uint8_t*>(PhysToVirt(physical).raw()); }
    }
#else
    if(length>usualBurst && burst>usualBurst)capacity=length<burst?length:burst;
#endif
    if(!bounce)bounce=static_cast<uint8_t*>(kmalloc(capacity));
    if(!bounce)return -12;
    uint64_t done=0;int result=0;
    while(done<length) {
        uint64_t count=length-done;if(count>capacity)count=capacity;
        // Copyin can fault on this file itself, so it precedes the file gate.
        const uint64_t copied=CopyIn(bounce,static_cast<const uint8_t*>(buffer)+done,count);
        if(!copied) { result=-14;break; }
        result=WriteResident(object,vnode,bounce,copied,offset);
        if(result<=0)break;
        done+=static_cast<uint64_t>(result);if(static_cast<uint64_t>(result)<count)break;
    }
#ifndef BROOK_HOST_TEST
    if(physical)for(uint32_t i=0;i<pages;++i)PmmUnrefPage(physical+uint64_t(i)*4096);
    else
#endif
        kfree(bounce);
    return done?static_cast<int>(done):result;
}
int FileObjectAppend(FileObject* object,Vnode* vnode,const void* buffer,uint64_t length,uint64_t* offset) {
    [[maybe_unused]] Operation operation;
    if(!length)return 0;
    if(UserPointer(buffer))return -22; // Never fault/copy user memory under gate.
    OffsetGate offsetHeld(object);
    Gate held(object);
    if(object->mappingError)return object->mappingError;
    VnodeStat stat{};int result=vnode->ops->stat(vnode,&stat);
    if(result)return result;
    uint64_t position=stat.size;
    result=WriteLocked(object,vnode,buffer,length,&position);
    if(result>0)*offset=position;
    return result;
}
bool FileObjectIsCanonicalLocked(FileObject* object,uint64_t index,PhysicalAddress physical) {
    RequireGate(object);
    auto* page=Find(object,index);
    return page && physical && page->physical==physical;
}
void FileObjectQuarantineLocked(FileObject* object,int error,uint64_t lastKnownPrefix) {
    RequireGate(object);
    if(error>=0)KernelPanic("file object: invalid mapping quarantine error");
    if(object->generation==~uint64_t{0})KernelPanic("file object: generation exhausted");
    object->mappingError=error;
    if(lastKnownPrefix<object->privateValidPrefix)object->privateValidPrefix=lastKnownPrefix;
    ++object->generation;
}
void FileObjectCompleteMappingRecoveryLocked(FileObject* object) {
    RequireGate(object);
    if(!object->mappingError)KernelPanic("file object: recovery without quarantine");
    if(object->generation==~uint64_t{0})KernelPanic("file object: generation exhausted");
    ClearPages(object);
    object->mappingError=0;object->privateValidPrefix=~uint64_t{0};++object->generation;
}
bool FileObjectExposeWritableLocked(FileObject* object,Vnode* vnode,uint64_t index,PhysicalAddress physical) {
    RequireGate(object);
    if(object->mappingError)return false;
    auto* page=Find(object,index);
    if(!page || !physical || page->physical!=physical || !vnode || vnode->type!=VnodeType::File || !vnode->ops ||
       !vnode->ops->stat || !vnode->ops->write || !vnode->ops->file_object ||
       vnode->ops->file_object(vnode)!=object)return false;
    if(!object->writebackVnode) {
        VfsRetain(vnode);
        const uint64_t flags=IrqSpinLockAcquire(&writebackLock);
        object->writebackVnode=vnode;object->writebackNext=writebackObjects;writebackObjects=object;
        IrqSpinLockRelease(&writebackLock,flags);
    }
    page->writeExposed=true;
    return true;
}
bool FileObjectExposeRangeLocked(FileObject* object,Vnode* vnode,uint64_t begin,uint64_t end) {
    RequireGate(object);
    if(begin>end || object->mappingError || !vnode || vnode->type!=VnodeType::File ||
       !vnode->ops || !vnode->ops->stat || !vnode->ops->write || !vnode->ops->file_object ||
       vnode->ops->file_object(vnode)!=object)return false;
    if(begin==end)return true;
    for(auto* bucket:Buckets(object))for(auto* page=bucket;page;page=page->next) {
        const uint64_t offset=page->index*4096;
        if(offset<end && (offset>=begin || begin-offset<4096) &&
           !FileObjectExposeWritableLocked(object,vnode,page->index,page->physical))return false;
    }
    return true;
}
static int WritebackLocked(FileObject* object,Vnode* vnode,uint64_t begin,uint64_t end,uint8_t* snapshot) {
    if(object->mappingError)return object->mappingError;
    int result=0;
    VnodeStat stat{};result=vnode->ops->stat(vnode,&stat);
    if(!result && object->pinCoherentPage) {
        for(auto* bucket:Buckets(object))for(auto* page=bucket;page;page=page->next) {
            const uint64_t offset=page->index*4096;
            if(page->writeExposed && offset<stat.size && offset<end && (offset>=begin || begin-offset<4096))
                return object->flushCoherent(vnode);
        }
        return 0;
    }
    if(!result)for(auto* bucket:Buckets(object)) {
        for(auto* page=bucket;page;page=page->next) {
            const uint64_t offset=page->index*4096;
            if(!page->writeExposed || offset>=stat.size || offset>=end ||
               (offset<begin && begin-offset>=4096))continue;
            uint64_t count=stat.size-offset;if(count>4096)count=4096;
            memcpy(snapshot,reinterpret_cast<void*>(PhysToVirt(page->physical).raw()),count);
            uint64_t done=0;
            while(done<count) {
                uint64_t position=offset+done;
                int written=vnode->ops->write(vnode,snapshot+done,count-done,&position);
                if(written<=0 || static_cast<uint64_t>(written)>count-done ||
                   position!=offset+done+static_cast<uint64_t>(written)) {
                    result=written<0?written:-5;break;
                }
                done+=static_cast<uint64_t>(written);
            }
            // Never clear exposure: a store racing this snapshot, or any
            // later store through an alias, must be captured by a retry.
            if(result)break;
        }
        if(result)break;
    }
    return result;
}
int FileObjectWriteback(FileObject* object,Vnode* vnode,uint64_t begin,uint64_t end) {
    [[maybe_unused]] Operation operation;
    if(begin>end)return -22;
    if(begin==end)return 0;
    if(!vnode || !vnode->ops || !vnode->ops->stat || !vnode->ops->write)return -95;
    {
        Gate held(object);
        if(object->mappingError)return object->mappingError;
        if(!object->writebackVnode)return 0;
        // Coherent backends already own the frame: no data snapshot or heap
        // allocation is needed to flush metadata.
        if(object->pinCoherentPage)return WritebackLocked(object,vnode,begin,end,nullptr);
    }
    // Allocate before taking the file gate. The backend never sees live mapped
    // memory: a concurrent user store can change it during filesystem I/O.
    auto* snapshot=static_cast<uint8_t*>(kmalloc(4096));if(!snapshot)return -12;
    int result;
    { Gate held(object);result=WritebackLocked(object,vnode,begin,end,snapshot); }
    kfree(snapshot);return result;
}
int FileObjectWritebackAll(bool (*include)(const Vnode*, const void*), const void* context) {
    [[maybe_unused]] Operation operation;
    uint64_t ceiling=0;
    uint64_t flags=IrqSpinLockAcquire(&writebackLock);
    for(auto* object=writebackObjects;object;object=object->writebackNext)
        if(object->orderId>ceiling)ceiling=object->orderId;
    IrqSpinLockRelease(&writebackLock,flags);
    if(!ceiling)return 0;
    uint8_t* snapshot=nullptr;
    int result=0;uint64_t cursor=0;
    for(;;) {
        FileObject* object=nullptr;Vnode* vnode=nullptr;
        flags=IrqSpinLockAcquire(&writebackLock);
        for(auto* candidate=writebackObjects;candidate;candidate=candidate->writebackNext)
            if(candidate->orderId>cursor && candidate->orderId<=ceiling &&
               (!object || candidate->orderId<object->orderId))object=candidate;
        if(object) { vnode=object->writebackVnode;VfsRetain(vnode);cursor=object->orderId; }
        IrqSpinLockRelease(&writebackLock,flags);
        if(!object)break;
        if(include && !include(vnode,context)){DropVnode(vnode);continue;}
        // The vnode pin retains the inode while allocation happens outside
        // every filesystem lock. One allocation serves all snapshot backends;
        // coherent tmpfs objects continue to flush even when it fails.
        if(!object->pinCoherentPage && !snapshot) {
            snapshot=static_cast<uint8_t*>(kmalloc(4096));
            if(!snapshot){if(!result)result=-12;DropVnode(vnode);continue;}
        }
        Vnode* retired=nullptr;
        {
            Gate held(object);
            // Another flush may have dequeued it while our temporary vnode pin
            // kept the object alive. Never consume a newly queued generation
            // without first flushing it under this same gate.
            if(object->writebackVnode) {
                const int error=WritebackLocked(object,vnode,0,~uint64_t{0},snapshot);
                if(!result && error)result=error;
                // Quarantined cache was flushed before the failed resize and
                // has accepted no writes since. Once all aliases retire it is
                // stale data, not pending dirty output: report the error but
                // release this queue pin instead of retaining an orphan forever.
                if((!error || object->mappingError) && !__atomic_load_n(&object->mappingRegistrations,__ATOMIC_ACQUIRE)) {
                    flags=IrqSpinLockAcquire(&writebackLock);
                    auto** link=&writebackObjects;
                    while(*link && *link!=object)link=&(*link)->writebackNext;
                    if(!*link)KernelPanic("file object: writeback queue missing");
                    *link=object->writebackNext;object->writebackNext=nullptr;
                    retired=object->writebackVnode;object->writebackVnode=nullptr;
                    IrqSpinLockRelease(&writebackLock,flags);
                    if(object->mappingError) {
                        ClearPages(object);
                    } else for(auto* bucket:Buckets(object))for(auto* page=bucket;page;page=page->next)page->writeExposed=false;
                }
            }
        }
        DropVnode(retired);DropVnode(vnode);
    }
    kfree(snapshot);return result;
}
#ifndef BROOK_HOST_TEST
namespace {
KMutex writebackWorkerGate;
bool writebackWorkerStarted=false;
bool writebackWorkerEnabled=false;
void WritebackWorker(void*) {
    int lastError=0;
    for(;;) {
        SchedulerSleepMs(5000);
        KMutexLock(&writebackWorkerGate);
        if(__atomic_load_n(&writebackWorkerEnabled,__ATOMIC_ACQUIRE)) {
            auto flags=IrqSpinLockAcquire(&writebackLock);
            const bool pending=writebackObjects!=nullptr;
            IrqSpinLockRelease(&writebackLock,flags);
            // Canonical snapshots precede filesystem/device durability. Empty
            // queues do not trigger periodic flushes of unrelated mounts.
            int error=pending?VfsSync(nullptr):0;
            const int fatError=FatFsBackgroundSync();
            if(!error)error=fatError;
            if(error && error!=lastError)SerialPrintf("file-writeback: periodic sync failed: %d; backing retained for retry\n",error);
            lastError=error;
        }
        KMutexUnlock(&writebackWorkerGate);
    }
}
}
void FileObjectStartWriteback() {
    if(writebackWorkerStarted)return;
    KMutexInit(&writebackWorkerGate);
    auto* worker=KernelThreadCreate("file-writeback",WritebackWorker,nullptr,3);
    if(!worker)KernelPanic("file writeback: could not create worker");
    writebackWorkerStarted=true;
    __atomic_store_n(&writebackWorkerEnabled,true,__ATOMIC_RELEASE);
    SchedulerAddProcess(worker);
}
void FileObjectStopWriteback() {
    if(!writebackWorkerStarted)return;
    __atomic_store_n(&writebackWorkerEnabled,false,__ATOMIC_RELEASE);
    KMutexLock(&writebackWorkerGate);KMutexUnlock(&writebackWorkerGate);
}
#endif
int FileObjectGrowMapped(FileObject* object,Vnode* vnode,uint64_t length) {
    [[maybe_unused]] Operation operation;
    Gate held(object);
    if(object->mappingError)return object->mappingError;
    if(!object->growMappedBacking)return -16;
    VnodeStat before{};int result=vnode->ops->stat(vnode,&before);
    if(result)return result;
    // Ordinary writes can extend EOF independently of the VFS first-pin gate.
    // Check the current size here so a racing extension cannot turn growth
    // into shrink.
    if(length<=before.size)return -16;
    result=object->growMappedBacking(vnode,length);
    if((before.size&4095) && !object->pinCoherentPage) {
        uint64_t visible=length;
        if(result) {
            VnodeStat after{};
            // Error does not imply rollback. If EOF cannot be observed, clear
            // the old invalid tail conservatively; the valid prefix survives.
            visible=vnode->ops->stat(vnode,&after) ? ~uint64_t{0} : after.size;
        }
        // Linux clears the whole old partial-page tail even when new EOF is
        // within that page. Do not touch independent private CoW frames. The
        // canonical frame stays alive, so no PTE/AS invalidation is needed.
        if(visible>before.size)
            ZeroResidentGap(object,before.size,(before.size|uint64_t{4095})+1);
    }
    // Do not flush or evict old canonical pages: live PTEs borrow these frames.
    // Even an error can commit the larger EOF. Revalidate prepared faults while
    // retaining the still-valid old prefix and every mapping/exposure lease.
    ++object->generation;
    return result;
}
int FileObjectTruncateUnmapped(FileObject* object,Vnode* vnode,uint64_t length) {
    [[maybe_unused]] Operation operation;
    // The caller excludes mappings and first-pin publication. Persist any
    // pending exposure before evicting the canonical cache, even on an error.
    int writeback=FileObjectWriteback(object,vnode,0,~uint64_t{0});if(writeback)return writeback;
    FileObjectPage* local[FileObject::InlinePageBuckets];
    PageBuckets retired{};int result;
    {
        Gate held(object);
        if(object->mappingError)return object->mappingError;
        result=vnode->ops->truncate(vnode,length);
        // A backend error does not imply rollback: ext2 can modify a tail or
        // inode before a later write/free fails. Never reopen stale cached
        // contents after an attempted resize, even when preserving its errno.
        retired=Buckets(object);
        if(retired.first==object->inlinePages) {
            memcpy(local,object->inlinePages,sizeof(local));
            retired.first=local;
        }
        memset(object->inlinePages,0,sizeof(object->inlinePages));
        object->pages=object->inlinePages;
        object->pageBucketCount=FileObject::InlinePageBuckets;object->residentPages=0;
        ++object->generation;
    }
    for(auto* bucket:retired)Release(object,bucket);
    if(retired.first!=local)kfree(retired.first);
    return result;
}
}
