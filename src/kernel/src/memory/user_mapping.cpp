#include "user_mapping.h"
#include "physical_memory.h"
#include "process.h"
#include "panic.h"
#include "string.h"
#include "heap.h"
#include "serial.h"
#include "file_object.h"
#include "vfs.h"
#include "mapping_access_timing.h"
#include "exec_limits.h"
#include "pageable_memory.h"

namespace brook {
// Source metadata and leaves are stable under AS.mutation. Destination is not
// published to the scheduler until the operation's parent shootdown completes.
static bool CloneLeaves(MappingTransaction& operation, AddressSpaceState* destination, uint16_t pid,bool failAfterCow) {
    auto* source = operation.Space();
    constexpr uint64_t physicalMask = 0x000FFFFFFFFFF000ULL;
    auto* pml4 = reinterpret_cast<uint64_t*>(PhysToVirt(source->pageTable.pml4).raw());
    auto* range = source->ranges.head;
    for (uint64_t i4=0; i4<256; ++i4) {
        if (!(pml4[i4]&VMM_PRESENT)) continue;
        auto* pdpt = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pml4[i4]&physicalMask)).raw());
        for (uint64_t i3=0; i3<512; ++i3) {
            if (!(pdpt[i3]&VMM_PRESENT)) continue;
            if (pdpt[i3]&(1ULL<<7)) return false;
            auto* pd = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pdpt[i3]&physicalMask)).raw());
            for (uint64_t i2=0; i2<512; ++i2) {
                if (!(pd[i2]&VMM_PRESENT)) continue;
                if (pd[i2]&(1ULL<<7)) return false;
                auto* pt = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pd[i2]&physicalMask)).raw());
                for (uint64_t i1=0; i1<512; ++i1) {
                    uint64_t raw = pt[i1];
                    if (!VmmLeafBacked(raw)) continue;
                    uint64_t address=(i4<<39)|(i3<<30)|(i2<<21)|(i1<<12);
                    while (range && range->range.end<=address) range=range->next;
                    // Every populated user leaf must have authoritative metadata.
                    if (!range || range->range.begin>address) return false;
                    const auto& mapping=range->range;
                    // DONTFORK: no child range; WIPEONFORK: child demand-faults zeroes.
                    if (mapping.forkFlags&(MappingForkSkip|MappingForkWipe)) continue;
                    bool managed=mapping.leafOwnership==MappingLeafOwnership::Managed;
                    bool cow=managed && mapping.sharing==MappingSharing::Private &&
                        (raw&(VMM_WRITABLE|PTE_COW_BIT));
                    uint64_t childFlags=raw&(VMM_USER|VMM_WRITABLE|VMM_NO_EXEC|PTE_COW_BIT|VMM_LEAF_CACHE_MASK);
                    if (cow) childFlags=(childFlags&~VMM_WRITABLE)|PTE_COW_BIT;
                    else if (mapping.sharing==MappingSharing::Shared) childFlags&=~PTE_COW_BIT;
                    PhysicalAddress physical(raw&physicalMask);
                    // Pin before publication. The locked CoW commit supplies its
                    // own child reference, replacing this anticipatory pin.
                    if (managed) PmmRefPage(physical);
                    auto result=VmmTryMapPage(destination->pageTable,VirtualAddress(address),physical,
                        childFlags,managed?MemTag::User:MemTag::Device,pid,(raw&VMM_PRESENT)!=0);
                    if (result!=VmmMapResult::Mapped) {
                        if (managed) PmmUnrefPage(physical);
                        return false;
                    }
                    if (cow) {
                        operation.RequireShootdown();
                        auto* childTable=reinterpret_cast<uint64_t*>(PhysToVirt(destination->pageTable.pml4).raw());
                        const uint64_t indices[]={i4,i3,i2};
                        for (uint64_t index:indices)
                            childTable=reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(childTable[index]&physicalMask)).raw());
                        auto* childLeaf=&childTable[i1];
                        VmmForkCommitCowShare(&pt[i1],childLeaf,*childLeaf,physical);
                        PmmUnrefPage(physical);
                        if(failAfterCow)return false;
                    }
                }
            }
        }
    }
    return true;
}
bool UserMappingClone(Process* actor, AddressSpaceState* source, AddressSpaceState* destination, uint16_t pid) {
    if (!actor || !source || !destination || source->kernel || destination->kernel ||
        source==destination || destination->ranges.head) return false;
    for (;;) {
        PageableMemoryFork paging(actor,source);
        MappingTransaction operation(actor,source);
        if(!operation.Lock())return false;
        uint64_t count=0, generation=source->generation;
        for (auto* node=source->ranges.head; node; node=node->next) ++count;
        uint64_t regions=0,pages=0;
        if(!PageableMemoryFork::BudgetLocked(source->ranges,regions,pages))return false;
        operation.Unlock();
        MappingRangePlan plan;
        if (!plan.Prepare(count) || !paging.Prepare(regions,pages,count)) return false;
        if(!operation.Lock())return false;
        if (source->generation!=generation) { operation.Unlock(); continue; }
        if(regions) {
            if(!paging.CaptureLocked())return false;
            operation.Unlock();
            if(!paging.PrepareUnlocked(pid,destination))return false;
            if(!operation.Lock())return false;
            if(source->generation!=generation || !paging.ValidateLocked()){operation.Unlock();continue;}
        }
        if(source->pagingAdmission.Exclusive() && !destination->pagingAdmission.ClaimExclusive())return false;
        for (auto* node=source->ranges.head; node; node=node->next) {
            MappingRange range=node->range;
            if(range.forkFlags&MappingForkSkip)continue; // MADV_DONTFORK
            if(range.kind==MappingKind::Pageable) {
                range.backing=paging.ChildBackingFor(range.backing);
                if(!range.backing)KernelPanic("paging: missing prepared fork backing");
            }
            if (!plan.Insert(destination->ranges,range))
                KernelPanic("mapping: preallocated fork metadata failed");
        }
        destination->pagingApplication=source->pagingApplication;
        destination->pagingReclaimEnabled=source->pagingReclaimEnabled;
        destination->pagingResidentTarget=source->pagingResidentTarget;
        destination->programBreak=source->programBreak;
        destination->programBreakLow=source->programBreakLow;
        destination->programBreakHigh=source->programBreakHigh;
        destination->mmapFloor=source->mmapFloor;
        destination->mmapNext=source->mmapNext;
        memcpy(destination->savedAuxv,source->savedAuxv,sizeof(source->savedAuxv));
        destination->savedAuxvWords=source->savedAuxvWords;
        destination->argumentStart=source->argumentStart;
        destination->argumentEnd=source->argumentEnd;
        destination->environmentEnd=source->environmentEnd;
        destination->membarrierPrivateRegistered=__atomic_load_n(
            &source->membarrierPrivateRegistered,__ATOMIC_ACQUIRE);
        destination->dumpable=__atomic_load_n(&source->dumpable,__ATOMIC_ACQUIRE);
        bool copied=CloneLeaves(operation,destination,pid,paging.FailAfterCow());
        operation.Unlock();
        return copied;
    }
}
bool UserMappingReadResidentPage(AddressSpaceState* space,uint64_t address,uint64_t identity,void* out) {
    if(!space || space->kernel || !out || (address&4095))return false;
    KRwLockWriteLock(&space->mutation);
    const auto* range=MappingRangeFind(space->ranges,address);
    const uint64_t leaf=VmmReadLeaf(space->pageTable,VirtualAddress(address));
    const bool valid=range && range->identity==identity && (range->protection&1) &&
        !(range->dumpFlags&MappingSecret) && range->kind!=MappingKind::Device && (leaf&(VMM_PRESENT|VMM_USER))==(VMM_PRESENT|VMM_USER);
    // The mapping lock stabilizes the leaf and its RAM lifetime throughout
    // the copy, including against COW replacement. No fault-in or foreign CR3.
    if(valid)memcpy(out,reinterpret_cast<const void*>(PhysToVirt(VmmLeafPhysical(leaf)).raw()),4096);
    KRwLockWriteUnlock(&space->mutation);
    return valid;
}
// The caller holds AS.mutation. A shared owner can publish an absent leaf,
// but clearing or replacing an existing leaf requires the exclusive lock.
static uint32_t ReadArgumentsLocked(AddressSpaceState* space, uint64_t offset, void* buffer,
                                    uint32_t capacity, bool forCoreDump, bool environment) {
    uint32_t copied=0;
    const uint64_t begin=environment?space->argumentEnd:space->argumentStart,end=environment?space->environmentEnd:space->argumentEnd;
    if (begin>=VIRTUAL_NULL_GUARD && end>=begin && end<0x0000800000000000ULL &&
        end-begin<=EXEC_ARG_BYTES && offset<end-begin) {
        // Linux probes the final argument byte before reading the vector.
        // A PROT_NONE argument tail is EOF, not forced access to hidden data.
        const auto* tail=MappingRangeFind(space->ranges,end-1);
        const uint64_t last=VmmReadLeaf(space->pageTable,VirtualAddress(end-1));
        if (!tail || tail->kind==MappingKind::Device || !(tail->protection&1) || !(last&VMM_PRESENT) || !(last&VMM_USER)) {
            return 0;
        }
        uint64_t address=begin+offset,remaining=end-address;
        if (remaining>capacity) remaining=capacity;
        while (remaining) {
            const uint64_t leaf=VmmReadLeaf(space->pageTable,VirtualAddress(address));
            const auto* range=MappingRangeFind(space->ranges,address);
            if (!range || range->kind==MappingKind::Device || !(range->protection&1) || !(leaf&VMM_PRESENT) || !(leaf&VMM_USER) ||
                (range->dumpFlags & MappingSecretFd) ||
                (forCoreDump && (range->dumpFlags & MappingSecret))) break;
            uint64_t chunk=4096-(address&4095);if (chunk>remaining) chunk=remaining;
            const auto* source=reinterpret_cast<const uint8_t*>(PhysToVirt(VmmLeafPhysical(leaf)).raw())+(address&4095);
            memcpy(static_cast<uint8_t*>(buffer)+copied,source,chunk);
            copied+=chunk;address+=chunk;remaining-=chunk;
        }
    }
    return copied;
}

uint32_t UserMappingReadArguments(AddressSpaceState* space, uint64_t offset, void* buffer,
                                  uint32_t capacity, bool forCoreDump, bool environment)
{
    if (!space || space->kernel || !buffer || !capacity) return 0;
    KRwLockWriteLock(&space->mutation);
    const auto copied = ReadArgumentsLocked(space, offset, buffer, capacity, forCoreDump, environment);
    KRwLockWriteUnlock(&space->mutation);
    return copied;
}

int UserMappingTryReadArguments(AddressSpaceState* space, uint64_t offset, void* buffer, uint32_t capacity)
{
    if (!space || space->kernel || !buffer || !capacity) return 0;
    if (!KRwLockTryReadLock(&space->mutation)) return -11;
    const auto copied = ReadArgumentsLocked(space, offset, buffer, capacity, false, false);
    KRwLockReadUnlock(&space->mutation);
    return static_cast<int>(copied);
}

struct BufferFrame { PhysicalAddress physical; uint64_t retired; };
struct BufferMapping { KMutex retirementLock;uint64_t pages;BufferFrame frames[1]; };
static void ReleaseBufferMapping(void* object) {
    auto* buffer=static_cast<BufferMapping*>(object);
    for (uint64_t i=0;i<buffer->pages;++i) PmmUnrefPage(buffer->frames[i].physical);
    kfree(buffer);
}
MappingBacking* UserMappingBufferSnapshot(uint64_t kernelAddress,uint64_t length) {
    if (!kernelAddress || (kernelAddress&4095) || !length || (length&4095) ||
        length>~uint64_t{0}-kernelAddress) return nullptr;
    uint64_t pages=length/4096;
    if (pages>(~uint64_t{0}-sizeof(BufferMapping))/sizeof(BufferFrame)) return nullptr;
    auto* buffer=static_cast<BufferMapping*>(kmalloc(sizeof(BufferMapping)+(pages-1)*sizeof(BufferFrame)));
    if (!buffer) return nullptr;
    KMutexInit(&buffer->retirementLock);buffer->pages=0;
    for (uint64_t i=0;i<pages;++i) {
        auto physical=VmmVirtToPhys(KernelPageTable,VirtualAddress(kernelAddress+i*4096));
        if (!physical || !PmmRefPageIfAlive(physical)) { ReleaseBufferMapping(buffer);return nullptr; }
        buffer->frames[buffer->pages++]={physical,0};
    }
    auto* descriptor=MappingBackingCreate(buffer,ReleaseBufferMapping);
    if (!descriptor) ReleaseBufferMapping(buffer);
    return descriptor;
}
bool UserMappingBufferRead(MappingBacking* descriptor,uint64_t offset,void* destination,uint64_t length) {
    if(!descriptor || descriptor->release!=ReleaseBufferMapping || (!destination && length))return false;
    const auto* buffer=static_cast<const BufferMapping*>(descriptor->object);
    if(!buffer || buffer->pages>~uint64_t{0}/4096)return false;
    const uint64_t bytes=buffer->pages*4096;
    if(offset>bytes || length>bytes-offset)return false;
    auto* out=static_cast<uint8_t*>(destination);
    while(length){
        const uint64_t inPage=offset&4095,chunk=(4096-inPage)<length?(4096-inPage):length;
        const auto* source=reinterpret_cast<const uint8_t*>(PhysToVirt(buffer->frames[offset/4096].physical).raw());
        memcpy(out,source+inPage,chunk);out+=chunk;offset+=chunk;length-=chunk;
    }
    return true;
}
const void* UserMappingBufferPage(MappingBacking* descriptor,uint64_t page) {
    if(!descriptor || descriptor->release!=ReleaseBufferMapping)return nullptr;
    const auto* buffer=static_cast<const BufferMapping*>(descriptor->object);
    if(!buffer || page>=buffer->pages)return nullptr;
    return reinterpret_cast<const void*>(PhysToVirt(buffer->frames[page].physical).raw());
}
static int PrepareBufferAlias(MappingTransaction& operation,const UserMappingRequest& request,void*) {
    auto* buffer=static_cast<BufferMapping*>(request.range.backing->object);
    for (uint64_t i=0;i<request.preparedPages;++i) {
        auto physical=buffer->frames[request.range.offset/4096+i].physical;PmmRefPage(physical);
        if (!operation.StagePage(i,physical,true)) { PmmUnrefPage(physical);return -12; }
    }
    return 0;
}
bool UserMappingConfigureBuffer(UserMappingRequest& request,MappingBacking* descriptor) {
    if (!descriptor || descriptor->release!=ReleaseBufferMapping || !request.length ||
        (request.length&4095) || (request.range.offset&4095) || (request.range.protection&~3u)) return false;
    auto* buffer=static_cast<BufferMapping*>(descriptor->object);
    uint64_t bytes=buffer->pages*4096;
    if (request.range.offset>=bytes || request.length>bytes-request.range.offset) return false;
    request.range.backing=descriptor;request.range.kind=MappingKind::Device;
    request.range.sharing=MappingSharing::Shared;request.range.leafOwnership=MappingLeafOwnership::Managed;
    request.range.maximumProtection&=3u;
    request.preparedPages=request.length/4096;request.prepare=PrepareBufferAlias;
    return true;
}
void UserFramebufferPublish(Process* process,MappingBacking* descriptor,uint32_t* pixels,uint32_t bytes,
                             uint32_t width,uint32_t height,uint32_t stride) {
    if (descriptor && descriptor->release!=ReleaseBufferMapping) KernelPanic("mapping: invalid framebuffer descriptor");
    if (descriptor) {
        auto* buffer=static_cast<BufferMapping*>(descriptor->object);
        if (!pixels || !bytes || !width || !height || stride<width ||
            static_cast<uint64_t>(stride)*4>bytes/height || bytes>buffer->pages*4096)
            KernelPanic("mapping: invalid framebuffer geometry");
    } else if (pixels || bytes || width || height || stride) KernelPanic("mapping: unretained framebuffer source");
    MappingBackingRef(descriptor);
    KMutexLock(&process->framebufferLock);
    auto* previous=process->fbBacking;process->fbBacking=descriptor;
    process->fbVirtual=pixels;process->fbVirtualSize=bytes;
    process->fbVfbWidth=width;process->fbVfbHeight=height;process->fbVfbStride=stride;ProcessFramebufferMarkDirty(process);
    KMutexUnlock(&process->framebufferLock);MappingBackingUnref(previous);
}
int64_t UserMappingBufferAlias(Process* actor,AddressSpaceState* space,MappingBacking* descriptor,uint32_t protection) {
    if (!descriptor || descriptor->release!=ReleaseBufferMapping || !protection || (protection&~3u)) return -22;
    auto* buffer=static_cast<BufferMapping*>(descriptor->object);
    UserMappingRequest request{};
    request.length=buffer->pages*4096;request.preparedPages=buffer->pages;request.prepare=PrepareBufferAlias;
    request.range={0,request.length,0,0,descriptor,protection,protection,MappingKind::Device,
                   MappingSharing::Shared,MappingLeafOwnership::Managed};
    if (!UserMappingConfigureBuffer(request,descriptor)) return -22;
    return UserMappingCreate(actor,space,request);
}
struct BufferRetirementGuard {
    BufferMapping* buffer;
    explicit BufferRetirementGuard(BufferMapping* value):buffer(value) { KMutexLock(&buffer->retirementLock); }
    ~BufferRetirementGuard() {
        // Constructed before the mapping transaction: its destructor/ACK always
        // runs first, including early returns after a partial committed removal.
        for (uint64_t i=0;i<buffer->pages;++i) {
            auto& frame=buffer->frames[i];
            while (frame.retired) { --frame.retired;PmmUnrefPage(frame.physical); }
        }
        KMutexUnlock(&buffer->retirementLock);
    }
};
struct BufferRetirementContext { AddressSpaceState* space;BufferMapping* buffer;MappingBacking* descriptor; };
static void RetireBufferLeaf(VirtualAddress address,VmmOwnedLeaf leaf,void* opaque) {
    const auto raw=leaf.raw;
    auto& context=*static_cast<BufferRetirementContext*>(opaque);
    const auto* range=MappingRangeFind(context.space->ranges,address.raw());
    if (!range || range->backing!=context.descriptor) KernelPanic("mapping: buffer retirement range changed");
    uint64_t index=(range->offset+address.raw()-range->begin)/4096;
    if (index>=context.buffer->pages || context.buffer->frames[index].physical!=VmmLeafPhysical(raw))
        KernelPanic("mapping: buffer retirement frame changed");
    auto& count=context.buffer->frames[index].retired;
    if (count==~uint64_t{0}) KernelPanic("mapping: buffer retirement count exhausted");
    ++count;
}
static int64_t RemoveBufferMappings(Process* actor,AddressSpaceState* space,MappingBacking* descriptor) {
    auto* buffer=static_cast<BufferMapping*>(descriptor->object);
    BufferRetirementGuard retirement(buffer);
    MappingTransaction operation(actor,space,nullptr,descriptor);
    // Exact whole-node removals use no split nodes. Per-frame retirement counters
    // were reserved with the immutable source snapshot, so exit needs no heap.
    if (!operation.PrepareRanges(0)) return -12;
    if(!operation.Lock())return -12;
    for (auto* node=space->ranges.head;node;node=node->next) if (node->range.backing==descriptor) {
        uint64_t count=0;
        if (!operation.RangeLeafCount(node->range.begin,node->range.end,count) ||
            !operation.CanReplaceRange(node->range.begin,node->range.end)) return -22;
    }
    BufferRetirementContext context{space,buffer,descriptor};
    for (auto* node=space->ranges.head;node;) {
        auto* next=node->next;
        if (node->range.backing==descriptor &&
            !operation.RemoveMappingWithRetirer(node->range.begin,node->range.end,RetireBufferLeaf,&context))
            KernelPanic("mapping: preflighted buffer removal failed");
        node=next;
    }
    return 0;
}
int64_t UserMappingRemoveBacking(Process* actor,AddressSpaceState* space,MappingBacking* backing) {
    if (!actor || !space || !backing) return -22;
    if (backing->release==ReleaseBufferMapping) return RemoveBufferMappings(actor,space,backing);
    for (;;) {
        MappingTransaction operation(actor,space);if(!operation.Lock())return -12;
        uint64_t count=0,generation=space->generation;
        for (auto* node=space->ranges.head;node;node=node->next) if (node->range.backing==backing) {
            uint64_t leaves=0;
            if (!operation.RangeLeafCount(node->range.begin,node->range.end,leaves)) return -22;
            if (leaves>~uint64_t{0}-count) return -12;
            count+=leaves;
        }
        operation.Unlock();
        if (!operation.Prepare(count,0) || !operation.PrepareRanges(0)) return -12;
        if(!operation.Lock())return -12;if (space->generation!=generation) continue;
        uint64_t required=0;
        for (auto* node=space->ranges.head;node;node=node->next) if (node->range.backing==backing) {
            uint64_t leaves=0;
            if (!operation.RangeLeafCount(node->range.begin,node->range.end,leaves) ||
                !operation.CanReplaceRange(node->range.begin,node->range.end)) return -22;
            if (leaves>count-required) { required=count+1;break; }
            required+=leaves;
        }
        if (required>count) continue;
        for (auto* node=space->ranges.head;node;) {
            auto* next=node->next;
            if (node->range.backing==backing && !operation.ReplaceMapping(node->range.begin,node->range.end))
                KernelPanic("mapping: preflighted backing removal failed");
            node=next;
        }
        return 0;
    }
}
int64_t UserMappingDetachAt(Process* actor,AddressSpaceState* space,uint64_t address,void (*release)(void*)) {
    if (!actor || !space || !release || (address & 4095)) return -22;
    MappingBacking* backing=nullptr;
    {
        MappingTransaction operation(actor,space);
        if (!operation.LockFaultRange(address,true)) return -22;
        const auto* range=MappingRangeFind(space->ranges,address);
        if (range && range->begin==address && range->backing && range->backing->release==release) {
            backing=range->backing;MappingBackingRef(backing);
        }
        operation.Unlock();
    }
    if (!backing) return -22;
    const int64_t result=UserMappingRemoveBacking(actor,space,backing);
    MappingBackingUnref(backing);
    return result;
}
struct StackPreparation { const uint8_t* arguments; uint64_t length,offset; };
static int PrepareStack(MappingTransaction& operation,const UserMappingRequest& request,void* opaque) {
    if (!operation.PrepareZeroed(MemTag::User,operation.Space()->allocationPid)) return -12;
    auto& preparation=*static_cast<StackPreparation*>(opaque);
    uint64_t copied=0;
    while (copied<preparation.length) {
        uint64_t position=preparation.offset+copied,offset=position&4095;
        uint64_t count=4096-offset;
        if (count>preparation.length-copied) count=preparation.length-copied;
        if (position/4096>=request.preparedPages) return -22;
        auto physical=operation.PreparedPage(position/4096);
        memcpy(reinterpret_cast<void*>(PhysToVirt(physical).raw()+offset),preparation.arguments+copied,count);
        copied+=count;
    }
    return 0;
}
int64_t UserMappingStack(Process* actor,AddressSpaceState* space,uint64_t size,
                          const void* arguments,uint64_t argumentLength,uint64_t* argumentAddress) {
    if (!size || (size&4095) || size>(1u<<20) || argumentLength>size/2 ||
        (argumentLength && !arguments) || !argumentAddress) return -22;
    StackPreparation preparation{static_cast<const uint8_t*>(arguments),argumentLength,(size-argumentLength)&~uint64_t{15}};
    UserMappingRequest request{};
    request.range={0,size,0,0,nullptr,3,3,MappingKind::Stack,MappingSharing::Private,MappingLeafOwnership::Managed};
    request.length=size;request.preparedPages=size/4096;request.prepare=PrepareStack;request.context=&preparation;
    int64_t base=UserMappingCreate(actor,space,request);
    if (base>=0) *argumentAddress=argumentLength?static_cast<uint64_t>(base)+preparation.offset:0;
    return base;
}
static bool UserInterval(uint64_t address, uint64_t length, uint64_t& end) {
    constexpr uint64_t limit = 0x0000800000000000ULL;
    if ((address & 4095) || !length || length > limit || address >= limit) return false;
    length = (length + 4095) & ~uint64_t{4095};
    if (length > limit-address) return false;
    end = address+length; return true;
}
static uint64_t PickMappingAddress(AddressSpaceState* space, const UserMappingRequest& request) {
    if (request.fixed) return request.hint;
    const uint64_t limit=request.low32?0x80000000ULL:USER_MMAP_END;
    if(request.length>limit-USER_MMAP_BASE)return 0;
    uint64_t start = request.hint >= USER_MMAP_BASE && request.hint < limit ?
        request.hint & ~uint64_t{4095} : request.low32?USER_MMAP_BASE:space->mmapFloor;
    if (start < USER_MMAP_BASE || start >= limit) start = USER_MMAP_BASE;
    // Holes whose unmap shootdown is still in flight are skipped, so a new
    // mapping never shares an address with a stale remote translation.
    // Known limit: if every fitting hole is pending (possible in the small
    // MAP_32BIT band), this fails with ENOMEM until the flush completes
    // instead of waiting for it.
    auto found = AddressSpaceFindSettledGap(space,start,request.length,USER_MMAP_BASE,limit);
    return found ? found : AddressSpaceFindSettledGap(space,USER_MMAP_BASE,request.length,USER_MMAP_BASE,limit);
}
// Some mappings, such as the initial user image, can have leaves without a
// MappingRange. A hole whose unmap shootdown is pending is also occupied:
// another CPU may still reach the old frames there. Call under AS mutation.
static bool ExactMappingOccupied(AddressSpaceState* space,uint64_t begin,uint64_t end) {
    if (MappingRangeFindGap(space->ranges,begin,end-begin,begin,end)!=begin) return true;
    if (AddressSpaceFlushPending(space,begin,end)) return true;
    uint64_t leaves=0;
    return !VmmCountRangeLeaves(space->pageTable,begin,end,&leaves) || leaves!=0;
}
int64_t UserMappingCreate(Process* actor, AddressSpaceState* space, const UserMappingRequest& request) {
    // Declared before every transaction so errors are printed only after AS /
    // file gates and transaction retirement have unwound. No successful calls
    // emit diagnostics; no backing pointers are inspected by the destructor.
    struct FailureTrace {
        Process* actor;
        const UserMappingRequest& request;
        const char* stage = nullptr;
        int64_t error = 0;
        uint64_t retired = 0, attempts = 0;
        int64_t Fail(const char* where,int64_t result) { stage=where;error=result;return result; }
        ~FailureTrace() {
            if (stage && actor && actor->straceEnabled && actor->straceErrorsOnly)
                SerialPrintf("[mapping-create-error:%u] stage=%s error=%ld hint=0x%lx length=%lu fixed=%u kind=%u prepared=%lu retired=%lu attempts=%lu\n",
                    actor->pid,stage,error,request.hint,request.length,unsigned(request.fixed),
                    unsigned(request.range.kind),request.preparedPages,retired,attempts);
        }
    } failure{actor,request};
    uint64_t checkedEnd;
    MappingRange checked = request.range;
    checked.begin = 0; checked.end = request.length;
    if (!actor || !space || (request.noReplace && !request.fixed) || (request.length & 4095) ||
        !UserInterval(request.fixed ? request.hint : 0,request.length,checkedEnd) ||
        (request.fixed && (request.hint < VIRTUAL_NULL_GUARD || checkedEnd > VIRTUAL_USER_END)) ||
        (request.range.protection & ~request.range.maximumProtection) ||
        (request.range.maximumProtection & ~7u) ||
        !MappingRangeValid(checked) ||
        (request.preparedPages && (request.preparedPages != request.length/4096 || !request.prepare))) return failure.Fail("request-validation",-22);
    if ((request.cacheFlags & ~VMM_LEAF_CACHE_MASK) ||
        (request.cacheFlags && (request.range.kind != MappingKind::Device ||
         request.range.leafOwnership != MappingLeafOwnership::Borrowed ||
         request.preparedPages != request.length / 4096))) return failure.Fail("cache-policy",-22);
    const bool lazyDevice = request.range.kind == MappingKind::Device &&
        request.range.backing && request.range.backing->deviceFault;
    if (!request.fixed && !request.preparedPages && !request.prepare &&
        (request.range.kind == MappingKind::File || lazyDevice)) {
        MappingTransaction operation(actor,space,request.range.backing);
        PmmThrottleForDrain();
        if (!operation.PrepareRanges(1)) return failure.Fail("range-node-storage",-12);
        operation.LockInsertion();
        auto* file=request.range.backing->file;
        if(file && file->mappingError)return failure.Fail("file-quarantine",file->mappingError);
        const uint64_t address=PickMappingAddress(space,request);
        if (!address)return failure.Fail("address-gap",-12);
        auto range=request.range;
        range.begin=address;range.end=address+request.length;range.identity=0;
        if (!operation.InsertRange(range))return failure.Fail("range-insert",-12);
        space->growth.Create(request.length,space->mmapNext,range.end,range.kind,
                             request.method,false,request.low32,request.hint!=0);
        if (!request.low32 && range.end>space->mmapNext)space->mmapNext=range.end;
        return static_cast<int64_t>(address);
    }
    const bool replaces=request.fixed && !request.noReplace;
    for (;;) {
        ++failure.attempts;
        PageableMemoryRetirement paging(actor);
        MappingTransaction operation(actor,space,request.range.backing);
        PmmThrottleForDrain();
        // Choosing an address and counting the retirement budget only need
        // the topology. Take the participating file gates at commit.
        KRwLockReadLock(&space->mutation);
        uint64_t address=PickMappingAddress(space,request);
        uint64_t end=address+request.length;
        const uint64_t generation=space->generation;
        uint64_t retired=0;
        const bool valid=address && (!replaces || VmmCountRangeLeaves(space->pageTable,address,end,&retired));
        const uint64_t pagingPages=valid && replaces ?
            PageableMemoryRetirement::Count(space->ranges,address,end):0;
        const bool occupied=request.noReplace && ExactMappingOccupied(space,address,end);
        KRwLockReadUnlock(&space->mutation);
        if(!address)return failure.Fail("address-gap",-12);
        if(!valid)return failure.Fail("retirement-count",-22);
        if(occupied)return failure.Fail("exact-address-occupied",-17);
        failure.retired=retired;
        if(!paging.Prepare(pagingPages))return failure.Fail("pageable-retirement-storage",-12);
        if (!operation.Prepare(retired,request.preparedPages)) return failure.Fail("page-record-storage",-12);
        if (!operation.PrepareRanges(replaces?3:1)) return failure.Fail("range-node-storage",-12);
        if (request.prepare) {
            int result = request.prepare(operation,request,request.context);
            if (result) return failure.Fail("backing-prepare",result);
        }
        for (uint64_t i=0;i<request.preparedPages;++i)
            if (!operation.PreparedPage(i)) return failure.Fail("prepared-page-missing",-12);
        for (;;) {
            if ((request.preparedPages || request.range.kind==MappingKind::Pageable) &&
                !VmmPrepareRange(space->pageTable,address,end,space->allocationPid))
                return failure.Fail("page-table-prepare",-12);
            if (replaces) {
                if(!operation.LockInterval(address,end))return failure.Fail("gate-set-commit",-12);
                break;
            }
            operation.LockInsertion();
            if(request.noReplace) {
                if(ExactMappingOccupied(space,address,end))
                    return failure.Fail("exact-address-occupied",-17);
                break;
            }
            if(MappingRangeFindGap(space->ranges,address,request.length,address,end)==address &&
               !AddressSpaceFlushPending(space,address,end)) break;
            // Another mapper claimed the gap during preparation, or mapped and
            // unmapped it with its shootdown still pending. Keep the prepared
            // pages and choose a fresh address under mutation.
            address=PickMappingAddress(space,request);
            if(!address)return failure.Fail("address-gap",-12);
            end=address+request.length;
            operation.Unlock();
        }
        if(request.range.backing && request.range.backing->file && request.range.backing->file->mappingError)
            return failure.Fail("file-quarantine",request.range.backing->file->mappingError);
        if (replaces && space->generation != generation) continue;
        MappingRange range = request.range;
        range.begin = address; range.end = end; range.identity = 0;
        if (replaces) {
            if (!operation.CanReplaceRange(address,end,&range,true)) return failure.Fail("range-replace-preflight",-12);
            if(!paging.Capture(space,address,end))return failure.Fail("pageable-retirement-capture",-16);
            // A fault may have populated another leaf without changing topology
            // while preparation was unlocked. Capacity failure changes nothing.
            if (!operation.ReplaceMapping(address,end,&range,true)) continue;
            paging.Commit();
        } else if (!operation.InsertRange(range)) return failure.Fail("range-insert",-12);
        uint64_t flags = VMM_USER | request.cacheFlags;
        if (!(range.protection & 4)) flags |= VMM_NO_EXEC;
        if (range.protection & 2) flags |= VMM_WRITABLE;
        MemTag tag = range.kind == MappingKind::Device && range.leafOwnership == MappingLeafOwnership::Borrowed ?
            MemTag::Device : MemTag::User;
        for (uint64_t i=0;i<request.preparedPages;++i)
            if (operation.Publish(i,VirtualAddress(address+i*4096),flags,tag,space->allocationPid,
                                  range.protection != 0) != VmmMapResult::Mapped)
                KernelPanic("mapping: preflighted page publication failed");
        space->growth.Create(request.length,space->mmapNext,end,range.kind,
                             request.method,request.fixed,request.low32,request.hint!=0);
        if (!request.fixed && !request.low32 && end > space->mmapNext) space->mmapNext = end;
        return static_cast<int64_t>(address);
    }
}
int64_t UserMappingRemove(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length) {
    uint64_t end;
    if (!actor || !space || !UserInterval(address,length,end)) return -22;
    // An exact small unmap can preallocate its maximum retirement storage,
    // avoid the global VMA generation retry, and take only the target inode.
    const uint64_t pages=(end-address)/4096;
    if(pages<=32) {
        MappingTransaction operation(actor,space);
        PmmThrottleForDrain();
        if(operation.Prepare(pages,0) && operation.PrepareRanges(0) &&
           operation.LockSingleRemoval(address,end) &&
           operation.ReplaceMapping(address,end)) {
            space->growth.Remove(pages);
            return 0;
        }
    }
    for (;;) {
        PageableMemoryRetirement paging(actor);
        MappingTransaction operation(actor,space);
        PmmThrottleForDrain();
        KRwLockReadLock(&space->mutation);
        uint64_t count=0;
        const bool valid=VmmCountRangeLeaves(space->pageTable,address,end,&count);
        const uint64_t pagingPages=valid ? PageableMemoryRetirement::Count(space->ranges,address,end):0;
        KRwLockReadUnlock(&space->mutation);
        if(!valid)return -22;
        if(!paging.Prepare(pagingPages))return -12;
        if (!operation.Prepare(count,0) || !operation.PrepareRanges(2)) return -12;
        if(!operation.LockInterval(address,end))return -12;
        if(PageableMemoryRetirement::Count(space->ranges,address,end)>pagingPages)continue;
        if (!operation.CanReplaceRange(address,end,nullptr,true)) return -12;
        if(!paging.Capture(space,address,end))return -16;
        if (!operation.ReplaceMapping(address,end,nullptr,true)) continue;
        paging.Commit();
        space->growth.Remove(pages);
        return 0;
    }
}
int64_t UserMappingProtect(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length, uint32_t protection) {
    uint64_t end;
    if (!actor || !space || (address & 4095) || (protection & ~7u)) return -22;
    if (!length) return 0;
    if (!UserInterval(address,length,end)) return -22;
    MappingTransaction operation(actor,space);
    if (!operation.PrepareRanges(2) || !operation.LockInterval(address,end)) return -12;
    for (uint64_t at=address;at<end;) {
        const auto* range = MappingRangeFind(space->ranges,at);
        if (!range) return -12;
        if (protection & ~range->maximumProtection) return -13;
        if (protection && range->backing && range->backing->file && range->backing->file->mappingError)
            return range->backing->file->mappingError;
        at = range->end < end ? range->end : end;
    }
    return operation.ProtectMapping(address,end,protection) ? 0 : -12;
}
int64_t UserMappingSync(Process* actor,AddressSpaceState* space,uint64_t address,uint64_t length,uint64_t flags) {
    if(!actor || !space || (address&4095) || (flags&~7ULL) || ((flags&1)&&(flags&4)))return -22;
    if(!length)return 0;
    uint64_t end;
    if(!UserInterval(address,length,end))return -12;
    int firstError=0;
    for(uint64_t at=address;at<end;) {
        MappingTransaction operation(actor,space);
        if(!operation.LockFaultRange(at,true))return firstError?firstError:-12;
        const auto* range=MappingRangeFind(space->ranges,at);
        if(!range) {
            if(!firstError)firstError=-12;
            uint64_t next=end;
            const auto* node=MappingRangeFirstEndingAfter(space->ranges,at);
            if(node && node->range.begin<next)next=node->range.begin;
            at=next;continue;
        }
        const uint64_t right=range->end<end?range->end:end;
        if(range->kind!=MappingKind::File || range->sharing!=MappingSharing::Shared) {at=right;continue;}
        MappingFaultSnapshot snapshot{};
        if(!operation.CaptureMapping(at,snapshot))return firstError?firstError:-12;
        const uint64_t beginOffset=range->offset+at-range->begin;
        const uint64_t endOffset=beginOffset+right-at;
        at=right;
        auto* backing=snapshot.range.backing;
        // snapshot's backing owns the vnode until operation destruction, even
        // if another task unmaps/closes the final userspace reference during I/O.
        operation.Unlock();
        int error=-95;
        if(backing && backing->file && backing->fileVnode) {
            auto* vnode=backing->fileVnode;
            error=FileObjectWriteback(backing->file,vnode,beginOffset,endOffset);
            if(!error)error=vnode->ops->fsync?vnode->ops->fsync(vnode):-95;
        }
        if(!firstError && error)firstError=error;
    }
    return firstError;
}
int64_t UserMappingAdviseFree(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address, length, end)) return -22;
    MappingTransaction operation(actor, space);
    const int error = operation.LockAnonymousInterval(address, end);
    // Reclamation is optional for MADV_FREE; retain the data until Brook
    // implements lazy reclaim. Validate the entire private anonymous range.
    return error == -95 ? -22 : error;
}

int64_t UserMappingAdviseDump(Process* actor,AddressSpaceState* space,uint64_t address,
                              uint64_t length,bool exclude) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address,length,end)) return -22;
    PageableDumpAdviceGuard advice(exclude);
    MappingTransaction operation(actor,space);
    if (!operation.PrepareRanges(2) || !operation.LockInterval(address,end)) return -12;
    for (uint64_t at=address;at<end;) {
        const auto* range=MappingRangeFind(space->ranges,at);
        if (!range) return -12;
        if (!exclude && (range->dumpFlags & MappingSecretFd)) return -22;
        const uint64_t stop=range->end<end?range->end:end;
        uint64_t leaves=0;
        if (exclude && range->kind!=MappingKind::Device && !operation.RangeLeafCount(at,stop,leaves))
            return -22;
        at=stop;
    }
    if (!operation.SetDumpExcluded(address,end,exclude)) return -12;
    if (exclude) for (uint64_t at=address;at<end;) {
        const auto* range=MappingRangeFind(space->ranges,at);
        const uint64_t stop=range->end<end?range->end:end;
        if (range->kind==MappingKind::Pageable)PageableMemoryMarkDumpExcluded(*range,at,stop);
        if (range->kind!=MappingKind::Device && !VmmRequireScrubRange(space->pageTable,at,stop))
            KernelPanic("mapping: unsupported leaf in secret range");
        at=stop;
    }
    return 0;
}

int64_t UserMappingAdviseFork(Process* actor, AddressSpaceState* space, uint64_t address,
                              uint64_t length, uint32_t advice) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address, length, end)) return -22;
    uint8_t mask = 0, bits = 0;
    switch (advice) {
    case 10: mask = bits = MappingForkSkip; break;        // MADV_DONTFORK
    case 11: mask = MappingForkSkip; break;               // MADV_DOFORK
    case 18: mask = bits = MappingForkWipe; break;        // MADV_WIPEONFORK
    case 19: mask = MappingForkWipe; break;               // MADV_KEEPONFORK
    default: return -22;
    }
    MappingTransaction operation(actor, space);
    if (!operation.PrepareRanges(2) || !operation.LockInterval(address,end)) return -12;
    for (uint64_t at = address; at < end;) {
        const auto* range = MappingRangeFind(space->ranges, at);
        if (!range) return -12;
        // Brook pager regions carry fork-time backing state; keep them inherited.
        if (range->kind == MappingKind::Pageable) return -22;
        if (advice == 11 && range->backing && range->backing->deviceFault) return -22;
        if (advice == 11 && (range->kind == MappingKind::Device || (range->dumpFlags & MappingSecretFd))) return -22; // VM_IO
        if (advice == 18 && (range->backing || range->sharing != MappingSharing::Private ||
            range->leafOwnership != MappingLeafOwnership::Managed ||
            (range->kind != MappingKind::Anonymous && range->kind != MappingKind::Heap &&
             range->kind != MappingKind::Stack))) return -22;
        at = range->end < end ? range->end : end;
    }
    return operation.SetForkFlags(address, end, mask, bits) ? 0 : -12;
}

// Guards are limited to ordinary private anonymous memory, the only kind whose
// pages can be dropped and later re-faulted as zeroes. Linux also accepts file
// and shared anonymous memory; callers (glibc thread stacks) only use private
// anonymous, and EINVAL is what Linux gives for the special kinds refused here.
static bool GuardableRange(const MappingRange& range) {
    return (range.kind==MappingKind::Anonymous || range.kind==MappingKind::Heap || range.kind==MappingKind::Stack) &&
           !range.backing && range.sharing==MappingSharing::Private &&
           range.leafOwnership==MappingLeafOwnership::Managed && !(range.dumpFlags&MappingSecret);
}
int64_t UserMappingRequireMapped(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address,length,end)) return -22;
    MappingTransaction operation(actor,space);
    if (!operation.LockInterval(address,end)) return -12;
    for (uint64_t at=address;at<end;) {
        const auto* range=MappingRangeFind(space->ranges,at);
        if (!range) return -12;
        at=range->end<end?range->end:end;
    }
    return 0;
}
int64_t UserMappingAdviseGuard(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length, bool install) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address,length,end)) return -22;
    // A guarded range's pages are meaningless, so install drops them first (Linux
    // zaps the range too); a later remove then faults in fresh zeroes.
    for (int pass=0;pass<2;++pass) {
        if (pass==1 && !install) break;
        if (pass==1) {
            // Discard outside the guard transaction (it takes its own locks).
            if (int error=UserMappingDiscardAnonymous(actor,space,address,length)) return error==-95?-22:error;
        }
        MappingTransaction operation(actor,space);
        if (!operation.PrepareRanges(2) || !operation.LockInterval(address,end)) return -12;
        for (uint64_t at=address;at<end;) {
            const auto* range=MappingRangeFind(space->ranges,at);
            if (!range) return -12;
            if (install && !GuardableRange(*range)) return -22;
            at=range->end<end?range->end:end;
        }
        if (pass==0 && install) continue; // validated; discard, then commit
        return operation.GuardMapping(address,end,install)?0:-12;
    }
    return -12;
}

int64_t UserMappingDiscardAnonymous(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length) {
    uint64_t end;
    if (!actor || !space || (address & 4095)) return -22;
    if (!length) return 0;
    if (!UserInterval(address,length,end)) return -22;
    for (;;) {
        PageableMemoryRetirement paging(actor);
        struct Addresses { uint64_t* data=nullptr; ~Addresses() { kfree(data); } } addresses;
        MappingTransaction operation(actor,space);
        if (int error=operation.LockAnonymousInterval(address,end)) return error;
        uint64_t pageableLeaves=0;
        for (uint64_t at=address;at<end;) {
            const auto* range=MappingRangeFind(space->ranges,at);
            if (!range) return -12;
            const bool pageable=range->kind==MappingKind::Pageable;
            if ((range->kind != MappingKind::Anonymous && range->kind != MappingKind::Heap &&
                 range->kind != MappingKind::Stack && !pageable) || (!pageable && range->backing) ||
                range->sharing != MappingSharing::Private ||
                range->leafOwnership != MappingLeafOwnership::Managed) return -95;
            if(pageable) {
                uint64_t leaves=0;
                if(!operation.RangeLeafCount(at,range->end<end?range->end:end,leaves))return -22;
                pageableLeaves+=leaves;
            }
            at=range->end<end?range->end:end;
        }
        uint64_t count=0;
        if (!operation.RangeLeafCount(address,end,count)) return -22;
        const uint64_t pagingPages=PageableMemoryRetirement::Count(space->ranges,address,end);
        if (!count && !pagingPages) return 0;
        if(pageableLeaves>count)KernelPanic("paging: discard leaf count mismatch");
        const uint64_t freshCount=count-pageableLeaves;
        const uint64_t generation=space->generation;
        operation.Unlock();
        if(!paging.Prepare(pagingPages))return -12;
        if (count>~uint64_t{0}/sizeof(uint64_t)) return -12;
        if(count)addresses.data=static_cast<uint64_t*>(kmalloc(count*sizeof(uint64_t)));
        if ((count && !addresses.data) || !operation.Prepare(count,freshCount) ||
            (freshCount && !operation.PrepareZeroed(MemTag::User,space->allocationPid))) return -12;
        if (int error=operation.LockAnonymousInterval(address,end)) return error;
        if (space->generation!=generation) continue;
        uint64_t actual=0;
        // Zero capacity is also a preflight: a leaf populated while preparation
        // was unlocked must cause a retry, not survive an entry reset to Zero.
        if (!VmmCollectRangeAddresses(space->pageTable,address,end,addresses.data,count,&actual)) continue;
        if(!paging.Capture(space,address,end))return -16;
        // Every replacement has storage and an existing page-table path before
        // the first detach. Never zero a shared CoW frame in place.
        uint64_t fresh=0;
        for (uint64_t i=0;i<actual;++i) {
            const uint64_t at=addresses.data[i];
            const auto* range=MappingRangeFind(space->ranges,at);
            if(range->kind==MappingKind::Pageable) {
                if(!operation.Detach(VirtualAddress(at)))KernelPanic("paging: preflighted discard detach failed");
                continue;
            }
            uint64_t flags=VMM_USER;
            if (range->protection & 2) flags|=VMM_WRITABLE;
            if (!(range->protection & 4)) flags|=VMM_NO_EXEC;
            if (!operation.Detach(VirtualAddress(at)) ||
                operation.Publish(fresh++,VirtualAddress(at),flags,MemTag::User,space->allocationPid,
                                  range->protection!=0)!=VmmMapResult::Mapped)
                KernelPanic("mapping: preflighted anonymous discard failed");
        }
        if(pagingPages)operation.Changed(false);
        paging.Commit(true);
        return 0;
    }
}
static UserPageAccess CheckPage(AddressSpaceState* space,uint64_t address,uint32_t access,bool& cow) {
    cow = false;
    const auto* range=MappingRangeFind(space->ranges,address);
    if (!range || !access || (access & ~range->protection)) return UserPageAccess::Denied;
    uint64_t leaf=VmmReadLeaf(space->pageTable,VirtualAddress(address));
    if (!(leaf & VMM_PRESENT)) return UserPageAccess::Missing;
    if (!(leaf & VMM_USER) || ((access & 4) && (leaf & VMM_NO_EXEC))) return UserPageAccess::Denied;
    if ((access & 2) && !(leaf & VMM_WRITABLE)) {
        cow = (leaf & PTE_COW_BIT) && range->sharing == MappingSharing::Private &&
            range->leafOwnership == MappingLeafOwnership::Managed;
        return UserPageAccess::Denied;
    }
    return UserPageAccess::Ready;
}
// Lock-free preflight for the common case: the leaf already grants the access
// to user mode. This removes the per-process AS.mutation convoy from every
// user copy, futex and ioctl argument page (Dell gen 433: TL2's render thread
// blocked ~3.9 s per 10 s here behind its own sibling threads' copies).
//
// Why no AS.mutation (and no sequence check) is needed:
// - The answer is advisory in both paths. The locked path also drops the
//   mutex before the caller touches memory, so a concurrent munmap/mprotect/
//   mremap can always invalidate it. User copies go through the current CR3
//   with fault fixup and re-run this check on a fault; robust-futex and other
//   physical-frame readers revalidate range and leaf under their own
//   transaction lock before dereferencing a frame.
// - A leaf that is present, VMM_USER and (for writes) writable / (for exec)
//   executable grants exactly what the owning user thread could do with a
//   plain load/store at that instant, so a kernel copy through it widens
//   nothing. It can only be stale in the same way as a racing user access.
// - Frame reuse: mutators clear the leaf, shoot down every CPU in tlbCpuMask
//   and retire frames only after the full ACK (MappingTransaction). A copying
//   CPU runs this CR3, so it is in the mask; once it ACKs, its next access
//   re-walks and faults to the fixup. No frame is reused under a copy.
// - Table lifetime: user page-table pages are freed only by
//   VmmDestroyUserPageTable at the final AddressSpaceUnref. Callers must keep
//   the AS referenced (the locked path's AddressSpaceRef already required a
//   live reference). VmmReadLeaf walks under the page-table spinlock and
//   returns a coherent snapshot, never a torn intermediate entry.
// Anything else (missing, hidden/PROT_NONE, CoW, kernel-only, read-only for a
// write) takes the authoritative locked path below, unchanged. One semantic
// difference: a write-only (PROT_WRITE) range reads as Ready here, as x86
// hardware and Linux copy_from_user both allow. Mapping timing counters
// measure only the locked path.
static bool LeafGrantsUserAccess(AddressSpaceState* space,uint64_t address,uint32_t access) {
    if (!access || (access & ~7u)) return false;
    const uint64_t leaf=VmmReadLeaf(space->pageTable,VirtualAddress(address));
    if ((leaf & (VMM_PRESENT|VMM_USER)) != (VMM_PRESENT|VMM_USER)) return false;
    if ((access & 2) && !(leaf & VMM_WRITABLE)) return false;
    if ((access & 4) && (leaf & VMM_NO_EXEC)) return false;
    return true;
}
UserPageAccess UserMappingPageAccess(Process* actor, AddressSpaceState* space, uint64_t address,
                                     uint32_t access, bool resolveCow) {
    if (!actor || !space || space->kernel || address >= 0x0000800000000000ULL) return UserPageAccess::Denied;
    if (LeafGrantsUserAccess(space,address,access)) return UserPageAccess::Ready;
    // Pin AS lifetime and cancellation protection before a potentially
    // blocking mutation lock. Read-only PTE/range checks need no file gates.
    MappingTransaction operation(actor,space);
    const uint64_t timingToken=MappingAccessTimingToken();
    const uint64_t timingBefore=(timingToken&1)?MappingAccessTimingClock():0;
    KRwLockWriteLock(&space->mutation);
    const uint64_t timingAcquired=(timingToken&1)?MappingAccessTimingClock():0;
    bool cow=false;auto status=CheckPage(space,address,access,cow);
    const uint64_t timingEnded=(timingToken&1)?MappingAccessTimingClock():0;
    KRwLockWriteUnlock(&space->mutation);
    if(timingToken&1)MappingAccessTimingRecord(timingToken,(access&2)!=0,timingBefore,
        timingAcquired,timingEnded,actor->pid,actor->incarnation);
    if (!resolveCow || !cow) return status;
    // Reacquire only the target range gate and revalidate before CoW.
    if (!operation.Prepare(1,0)) return UserPageAccess::OutOfMemory;
    if(!operation.LockFaultRange(address))return UserPageAccess::OutOfMemory;status=CheckPage(space,address,access,cow);
    if (!cow) return status;
    auto result=VmmCowResolveWrite(space->pageTable,VirtualAddress(address),space->allocationPid);
    if (result.result == VmmCowResult::OutOfMemory) return UserPageAccess::OutOfMemory;
    if (result.result != VmmCowResult::Resolved) return CheckPage(space,address,access,cow);
    const auto* range=MappingRangeFind(space->ranges,address);
    if (range && (range->dumpFlags & MappingSecret))
        PmmRequireScrub(VmmLeafPhysical(VmmReadLeaf(space->pageTable,VirtualAddress(address))));
    operation.RequireShootdown();
    if (result.retired && !operation.RetireFrame(result.retired)) KernelPanic("mapping: CoW retirement preflight mismatch");
    return UserPageAccess::Ready;
}
static int64_t SnapshotProgramBreak(AddressSpaceState* space) {
    KRwLockWriteLock(&space->mutation);auto value=space->programBreak;KRwLockWriteUnlock(&space->mutation);
    return static_cast<int64_t>(value);
}
int64_t UserMappingBreak(Process* actor,AddressSpaceState* space,uint64_t requested) {
    if (!actor || !space) return -12;
    for (;;) {
        MappingTransaction operation(actor,space);PmmThrottleForDrain();if(!operation.Lock())return SnapshotProgramBreak(space);
        const uint64_t previous=space->programBreak;
        if (!requested || requested<space->programBreakLow || requested>space->programBreakHigh || requested==previous)
            return static_cast<int64_t>(previous);
        const uint64_t oldEnd=(previous+4095)&~uint64_t{4095},newEnd=(requested+4095)&~uint64_t{4095};
        if (oldEnd==newEnd) { space->programBreak=requested;operation.Changed(false);return static_cast<int64_t>(requested); }
        uint64_t growth=newEnd>oldEnd?(newEnd-oldEnd)/4096:0,retired=0,extend=0;
        if (growth) {
            for (auto* node=MappingRangeFirstEndingAfter(space->ranges,oldEnd);node && node->range.begin<newEnd;node=node->next)
                if (node->range.end>oldEnd) return static_cast<int64_t>(previous);
            // As for mremap: never grow over a hole whose shootdown is pending.
            // The generation recheck after preparation keeps this valid.
            if (AddressSpaceFlushPending(space,oldEnd,newEnd)) return static_cast<int64_t>(previous);
            const auto* tail=MappingRangeFind(space->ranges,oldEnd-1);
            if (tail && tail->end==oldEnd && tail->kind==MappingKind::Heap && tail->protection==3 &&
                tail->maximumProtection==7 && tail->leafOwnership==MappingLeafOwnership::Managed &&
                tail->sharing==MappingSharing::Private && !tail->backing &&
                !tail->forkFlags && !tail->dumpFlags) extend=tail->identity; // Linux never merges differing VM_DONTCOPY/WIPEONFORK
        } else if (!operation.RangeLeafCount(newEnd,oldEnd,retired)) return static_cast<int64_t>(previous);
        const uint64_t generation=space->generation;operation.Unlock();
        if (!operation.Prepare(growth?growth:retired,growth) || !operation.PrepareRanges(3) ||
            (growth && (!operation.PrepareZeroed(MemTag::User,space->allocationPid) || !VmmPrepareRange(space->pageTable,oldEnd,newEnd,space->allocationPid)))) {
            if(!operation.Lock())return SnapshotProgramBreak(space);return static_cast<int64_t>(space->programBreak);
        }
        if(!operation.Lock())return SnapshotProgramBreak(space);if (space->generation!=generation || space->programBreak!=previous) continue;
        if (growth) {
            MappingRange heap{oldEnd,newEnd,0,0,nullptr,3,7,MappingKind::Heap,MappingSharing::Private,MappingLeafOwnership::Managed};
            if (extend ? !operation.ExtendRange(extend,newEnd) : !operation.InsertRange(heap)) return static_cast<int64_t>(previous);
            for (uint64_t i=0;i<growth;++i)
                if (operation.Publish(i,VirtualAddress(oldEnd+i*4096),VMM_USER|VMM_WRITABLE|VMM_NO_EXEC,
                                      MemTag::User,space->allocationPid)!=VmmMapResult::Mapped)
                    KernelPanic("mapping: preflighted heap publication failed");
        } else {
            if (!operation.CanReplaceRange(newEnd,oldEnd)) return static_cast<int64_t>(previous);
            if (!operation.ReplaceMapping(newEnd,oldEnd)) continue;
        }
        space->programBreak=requested;operation.Changed(false);return static_cast<int64_t>(requested);
    }
}
int64_t UserMappingResize(Process* actor,AddressSpaceState* space,uint64_t source,uint64_t oldLength,
                          uint64_t newLength,uint64_t flags,uint64_t destination,
                          UserRemapPreparation prepare,void* context) {
    constexpr uint64_t mayMove=1,fixed=2;
    uint64_t oldEnd,newEnd;
    if (!actor || !space || (flags & ~(mayMove|fixed)) || ((flags&fixed) && !(flags&mayMove)) ||
        !UserInterval(source,oldLength,oldEnd) || !UserInterval(0,newLength,newEnd)) return -22;
    oldLength=oldEnd-source;newLength=newEnd;
    const uint64_t movedLength=oldLength<newLength?oldLength:newLength;
    if (flags&fixed) {
        if (!UserInterval(destination,newLength,newEnd) || destination<VIRTUAL_NULL_GUARD || newEnd>VIRTUAL_USER_END ||
            (destination<oldEnd && source<newEnd)) return -22;
    }
    for (;;) {
        PageableMemoryGrowth growth(actor,space);
        PageableMemoryRetirement destinationPaging(actor),tailPaging(actor);
        MappingTransaction operation(actor,space);PmmThrottleForDrain();if(!operation.Lock())return -12;
        MappingFaultSnapshot snapshot{};
        if (!operation.CaptureMapping(source,snapshot) || snapshot.range.begin!=source || snapshot.range.end!=oldEnd) return -14;
        const bool pageable=snapshot.range.kind==MappingKind::Pageable;
        const bool growing=pageable && newLength>oldLength;
        if (snapshot.range.kind==MappingKind::Device && newLength>oldLength) return -22;
        if (newLength==oldLength && !(flags&fixed)) return static_cast<int64_t>(source);
        // Demand-mapped device leaves keep reverse records at their fault VA.
        if (snapshot.range.backing && snapshot.range.backing->deviceFault && (flags&fixed)) return -22;
        bool shrink=newLength<oldLength && !(flags&fixed),inPlace=false;
        uint64_t target=source,count=0;
        if (shrink) {
            if (!operation.RangeLeafCount(source+newLength,oldEnd,count)) return -22;
        } else if (!(flags&fixed)) {
            inPlace=source<VIRTUAL_USER_END && newLength<=VIRTUAL_USER_END-source;
            for (auto* node=space->ranges.head;inPlace && node && node->range.begin<source+newLength;node=node->next)
                if (node->range.begin>=oldEnd) { inPlace=false;break; }
            // Growing into a hole whose unmap shootdown is pending would let
            // stale remote translations reach the old frames. The commit
            // revalidates the generation, so this decision-time check holds.
            if (inPlace && AddressSpaceFlushPending(space,oldEnd,source+newLength)) inPlace=false;
            if (!inPlace) {
                if (!(flags&mayMove)) return -12;
                UserMappingRequest request{};request.length=newLength;
                target=PickMappingAddress(space,request);if (!target) return -12;
            }
        } else {
            target=destination;
            if (!operation.RangeLeafCount(target,target+newLength,count)) return -22;
        }
        if (!shrink && !inPlace && newLength<oldLength) {
            uint64_t tail=0;if (!operation.RangeLeafCount(source+newLength,oldEnd,tail)) return -22;
            count+=tail;
        }
        const uint64_t destinationPages=!shrink && !inPlace ?
            PageableMemoryRetirement::Count(space->ranges,target,target+newLength):0;
        const uint64_t tailPages=newLength<oldLength ?
            PageableMemoryRetirement::Count(space->ranges,source+newLength,oldEnd):0;
        operation.Unlock();
        if(!destinationPaging.Prepare(destinationPages) || !tailPaging.Prepare(tailPages))return -12;
        if(growing && !growth.Prepare(newLength))return -12;
        if (!operation.Prepare(count,0) || !operation.PrepareRanges(3)) return -12;
        if (newLength>oldLength && prepare) {
            int error=prepare(snapshot.range,newLength,context);if (error) return error;
        }
        if (!shrink && !inPlace && !VmmPrepareMove(space->pageTable,source,source+movedLength,target)) return -12;
        if(pageable && !shrink && (!inPlace || growing) && !VmmPrepareRange(space->pageTable,target,target+newLength,space->allocationPid))return -12;
        if(!operation.Lock())return -12;if (!operation.ValidateMapping(snapshot,source)) continue;
        if(growing && !growth.ValidateLocked(snapshot.range))return -12;
        if(growing && !inPlace && !growth.DestinationDisjointLocked(snapshot.range,target,target+newLength))return -22;
        if (shrink) {
            if (!operation.CanReplaceRange(source+newLength,oldEnd,nullptr,true)) return -12;
            if(!tailPaging.Capture(space,source+newLength,oldEnd))return -16;
            if (!operation.ReplaceMapping(source+newLength,oldEnd,nullptr,true)) continue;
            tailPaging.Commit();
            return static_cast<int64_t>(source);
        }
        if (inPlace) {
            if(!growing)return operation.ExtendRange(snapshot.range.identity,source+newLength)?static_cast<int64_t>(source):-12;
            if(!operation.GrowPageableMetadata(snapshot,source+newLength,growth.Backing()))return -12;
            growth.TransferLocked(snapshot.range);
            return static_cast<int64_t>(source);
        }
        if (!VmmCanMoveRange(space->pageTable,source,source+movedLength,target,(flags&fixed)!=0)) continue;
        uint64_t destinationLeaves=0,tailLeaves=0;
        if (!operation.RangeLeafCount(target,target+newLength,destinationLeaves) ||
            (newLength<oldLength && !operation.RangeLeafCount(source+newLength,oldEnd,tailLeaves))) return -22;
        if (destinationLeaves+tailLeaves>count) continue;
        MappingRange replacement=snapshot.range;replacement.begin=target;replacement.end=target+newLength;replacement.identity=0;
        if(growing){replacement.backing=growth.Backing();replacement.offset=0;}
        if (!operation.CanReplaceRange(target,target+newLength,&replacement,true) || !operation.CanReplaceRange(source,oldEnd,nullptr,true)) return -12;
        if(!destinationPaging.Capture(space,target,target+newLength) ||
           (newLength<oldLength && !tailPaging.Capture(space,source+newLength,oldEnd)))return -16;
        if (!operation.ReplaceMapping(target,target+newLength,&replacement,true)) continue;
        // Other CPUs may still translate the source to frames now live at
        // the target. The later source removal detaches nothing, so record it.
        operation.CoverMovedLeaves(source,oldEnd);
        if (!VmmMoveRange(space->pageTable,source,source+movedLength,target)) KernelPanic("mapping: preflighted move failed");
        if (!operation.ReplaceMapping(source,oldEnd,nullptr,true)) KernelPanic("mapping: source retirement changed under lock");
        if(growing)growth.TransferLocked(snapshot.range);
        destinationPaging.Commit();tailPaging.Commit();
        operation.RequireShootdown();
        if (target+newLength>space->mmapNext) {
            space->growth.Move(newLength,target+newLength-space->mmapNext);
            space->mmapNext=target+newLength;
        }
        return static_cast<int64_t>(target);
    }
}
}
