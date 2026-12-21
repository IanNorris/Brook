#include "mapping_transaction.h"
#include "physical_memory.h"
#include "heap.h"
#include "process.h"
#include "scheduler.h"
#include "apic.h"
#include "panic.h"
#include "string.h"
#include "file_object.h"

namespace brook {
// Defined with the operations that own the records, so units that link
// only the transaction code need no address-space unit.
void PendingUnmapFlush::Cover(AddressSpaceState* owner, uint64_t intervalBegin, uint64_t intervalEnd) {
    if (!owner || intervalBegin >= intervalEnd || (space && space != owner))
        KernelPanic("AS: invalid pending flush interval");
    const auto flags = IrqSpinLockAcquire(&owner->pendingFlushLock);
    if (!space) {
        space = owner; begin = intervalBegin; end = intervalEnd;
        next = owner->pendingFlushes; owner->pendingFlushes = this;
    } else {
        if (intervalBegin < begin) begin = intervalBegin;
        if (intervalEnd > end) end = intervalEnd;
    }
    IrqSpinLockRelease(&owner->pendingFlushLock, flags);
}
void PendingUnmapFlush::Complete() {
    if (!space) return;
    const auto flags = IrqSpinLockAcquire(&space->pendingFlushLock);
    auto** link = &space->pendingFlushes;
    while (*link && *link != this) link = &(*link)->next;
    if (!*link) KernelPanic("AS: pending flush not linked");
    *link = next;
    IrqSpinLockRelease(&space->pendingFlushLock, flags);
    space = nullptr; next = nullptr;
}
MappingTransaction::MappingTransaction(Process* actor, AddressSpaceState* space,MappingBacking* incoming,MappingBacking* onlyBacking)
    : actor_(actor), space_(space),incoming_(incoming),onlyBacking_(onlyBacking) {
    if (!actor_ || !space_ || space_->kernel)
        KernelPanic("mapping: transaction requires a user AS and process context");
#ifndef BROOK_HOST_TEST
    if (actor_ != ProcessCurrent()) KernelPanic("mapping: actor is not the executing task");
#endif
    // Enter before retaining resources: fatal cancellation cannot discard the
    // operation's stack while preparation or retirement blocks.
    SchedulerKernelRegionEnter(actor_);
    AddressSpaceRef(space_);MappingBackingRef(incoming_);MappingBackingRef(onlyBacking_);
}
MappingTransaction::~MappingTransaction() {
    Unlock();
    if (shootdown_) TlbShootdownUser(space_->pageTable.pml4.raw(),shootdownAddress_,
        __atomic_load_n(&space_->tlbCpuMask,__ATOMIC_ACQUIRE));
    // Only now can no CPU reach a retired frame through these addresses.
    pendingFlush_.Complete();
    for (uint64_t i = 0; i < retiredCount_; ++i)
        if (retired_[i].managed) PmmUnrefPage(VmmLeafPhysical(retired_[i].raw));
    for (uint64_t i = 0; i < backingCount_; ++i)
        backings_[i].release(backings_[i].pointer);
    for (uint64_t i = 0; i < freshCapacity_; ++i)
        if (fresh_[i].physical && fresh_[i].managed && !fresh_[i].published) PmmUnrefPage(fresh_[i].physical);
    // Finish explicitly before leaving cancellation protection. C++ member
    // destructors otherwise run after this body, too late to own finalizers.
    ranges_.Finish();
    MappingBackingUnref(snapshotBacking_);
    if(retired_!=inlineRetired_)kfree(retired_);
    if(fresh_!=inlineFresh_)kfree(fresh_);
    if(backings_!=inlineBackings_)kfree(backings_);
    fileGates_.Finish();
    MappingBackingUnref(incoming_);MappingBackingUnref(onlyBacking_);
    AddressSpaceUnref(space_);
    SchedulerKernelRegionLeave(actor_);
}
static void* AllocateRecords(uint64_t count, uint64_t size) {
    if (!count) return nullptr;
    if (count > ~uint64_t{0} / size) return nullptr;
    void* memory = kmalloc(count * size);
    if (memory) memset(memory, 0, count * size);
    return memory;
}
bool MappingTransaction::Prepare(uint64_t retiredCapacity, uint64_t freshCapacity,
                                 uint64_t backingCapacity) {
    if (locked_ || prepared_) KernelPanic("mapping: prepare under lock or repeated prepare");
    prepared_ = true;
    retired_ = retiredCapacity==1?inlineRetired_:static_cast<RetiredLeaf*>(AllocateRecords(retiredCapacity, sizeof(RetiredLeaf)));
    fresh_ = freshCapacity==1?inlineFresh_:static_cast<FreshPage*>(AllocateRecords(freshCapacity, sizeof(FreshPage)));
    backings_ = backingCapacity==1?inlineBackings_:static_cast<Backing*>(AllocateRecords(backingCapacity, sizeof(Backing)));
    // Capacity is assigned only for successfully allocated storage, including
    // partial failures: the destructor never indexes a null allocation.
    retiredCapacity_ = retired_ ? retiredCapacity : 0;
    freshCapacity_ = fresh_ ? freshCapacity : 0;
    backingCapacity_ = backings_ ? backingCapacity : 0;
    return (!retiredCapacity || retired_) && (!freshCapacity || fresh_) &&
           (!backingCapacity || backings_);
}
bool MappingTransaction::PrepareZeroed(MemTag tag, uint16_t pid) {
    if (locked_ || !prepared_ || tag == MemTag::Device)
        KernelPanic("mapping: invalid managed-page preparation");
    for (uint64_t i = 0; i < freshCapacity_; ++i) {
        if (fresh_[i].physical) KernelPanic("mapping: duplicate prepared page");
        auto physical = PmmAllocPage(tag, pid);
        if (!physical) return false;
        fresh_[i].physical = physical;
        fresh_[i].managed = true;
        memset(reinterpret_cast<void*>(PhysToVirt(physical).raw()), 0, 4096);
    }
    return true;
}
bool MappingTransaction::StagePage(uint64_t index, PhysicalAddress physical, bool managed) {
    if (locked_) KernelPanic("mapping: staging a page under lock");
    if (index >= freshCapacity_ || fresh_[index].physical || !physical || (physical.raw() & 4095)) return false;
    fresh_[index].physical = physical; fresh_[index].managed = managed; return true;
}
PhysicalAddress MappingTransaction::PreparedPage(uint64_t index) const {
    return index < freshCapacity_ ? fresh_[index].physical : PhysicalAddress{};
}
bool MappingTransaction::Lock() {
    if (locked_ || faultScoped_) KernelPanic("mapping: recursive or widened mutation lock");
    if(!fileGates_.Lock(space_,incoming_,onlyBacking_))return false;
    locked_ = true; ++lockEpoch_;return true;
}
void MappingTransaction::LockInsertion() {
    if(locked_ || faultScoped_ || onlyBacking_)KernelPanic("mapping: invalid insertion lock");
    fileGates_.LockInsertion(space_,incoming_);
    locked_=true;++lockEpoch_;
}
bool MappingTransaction::LockInterval(uint64_t begin,uint64_t end) {
    if(locked_ || faultScoped_ || onlyBacking_ || begin>=end)
        KernelPanic("mapping: invalid interval lock");
    const bool acquired=!incoming_ && end-begin==4096 ? fileGates_.LockAddress(space_,begin) :
        fileGates_.Lock(space_,incoming_,nullptr,begin,end);
    if(!acquired)return false;
    locked_=true;++lockEpoch_;return true;
}
bool MappingTransaction::LockSingleRemoval(uint64_t begin,uint64_t end) {
    if(locked_ || faultScoped_ || incoming_ || onlyBacking_)
        KernelPanic("mapping: invalid single-range removal lock");
    if(!fileGates_.LockAddress(space_,begin))return false;
    auto* node=MappingRangeFirstEndingAfter(space_->ranges,begin);
    if(node && node->range.begin<end && node->range.begin>begin) {
        fileGates_.Unlock();return false;
    }
    if(node && node->range.begin<=begin && node->next && node->next->range.begin<end) {
        fileGates_.Unlock();return false;
    }
    locked_=true;++lockEpoch_;return true;
}
bool MappingTransaction::LockFaultRange(uint64_t address,bool shared) {
    if (locked_ || incoming_ || onlyBacking_ || anonymousScoped_)
        KernelPanic("mapping: invalid fault range lock");
    faultScoped_ = true;sharedFault_=shared;
    if (!fileGates_.LockAddress(space_,address,shared)) return false;
    locked_ = true; ++lockEpoch_;
    const auto* range = MappingRangeFind(space_->ranges,address);
    faultBegin_ = range ? range->begin : 0;
    faultEnd_ = range ? range->end : 0;
    return true;
}
int MappingTransaction::LockAnonymousInterval(uint64_t begin,uint64_t end) {
    if(locked_ || incoming_ || onlyBacking_ ||
       (faultScoped_ && (!anonymousScoped_ || begin!=faultBegin_ || end!=faultEnd_)))
        KernelPanic("mapping: invalid or widened anonymous interval scope");
    if(int error=fileGates_.LockAnonymousInterval(space_,begin,end))return error;
    faultScoped_=anonymousScoped_=true;faultBegin_=begin;faultEnd_=end;
    locked_=true;++lockEpoch_;return 0;
}
bool MappingTransaction::FaultScopeContains(uint64_t address) const {
    return !faultScoped_ || (address >= faultBegin_ && address < faultEnd_);
}
void MappingTransaction::Unlock() {
    if (locked_) { locked_ = false; fileGates_.Unlock(); }
}
void MappingTransaction::Changed(bool requiresShootdown) {
    if (!locked_ || sharedFault_) KernelPanic("mapping: change without exclusive mutation lock");
    if (!++space_->generation) KernelPanic("mapping: generation exhausted");
    if(requiresShootdown) { shootdown_=true;shootdownAddress_=0; }
}
bool MappingTransaction::Borrowed(VirtualAddress address, uint64_t) const {
    if (const auto* range = MappingRangeFind(space_->ranges,address.raw()))
        return range->leafOwnership == MappingLeafOwnership::Borrowed;
    return false;
}
bool MappingTransaction::Detach(VirtualAddress address,VmmOwnedLeaf* captured) {
    if (!locked_ || !FaultScopeContains(address.raw())) KernelPanic("mapping: detach outside locked scope");
    if(captured)*captured={};
    if (retiredCount_ == retiredCapacity_) return false;
    const auto owned=VmmDetachOwnedPage(space_->pageTable, address);
    const auto old=owned.raw;
    if(captured)*captured=owned;
    if (old) {
        retired_[retiredCount_++] = {old, !Borrowed(address, old)};
        pendingFlush_.Cover(space_,address.raw(),address.raw()+4096);
        Changed();
    }
    return true;
}
VmmMapResult MappingTransaction::Publish(uint64_t index, VirtualAddress address,
                                        uint64_t flags, MemTag tag, uint16_t pid, bool accessible) {
    if (!locked_ || !FaultScopeContains(address.raw()) || index >= freshCapacity_ ||
        !fresh_[index].physical || fresh_[index].published)
        KernelPanic("mapping: invalid prepared publication");
    if (tag == MemTag::Device && fresh_[index].managed)
        KernelPanic("mapping: managed prepared page cannot use borrowed Device tag");
    const auto* range=MappingRangeFind(space_->ranges,address.raw());
    if (accessible && range && range->backing && range->backing->file && range->backing->file->mappingError)
        return VmmMapResult::InvalidAddress;
    if(accessible && (flags&VMM_WRITABLE) && range && range->kind==MappingKind::File &&
       range->sharing==MappingSharing::Shared) {
        auto* backing=range->backing;
        if(!backing || !backing->file || !backing->fileVnode ||
           !FileObjectExposeWritableLocked(backing->file,backing->fileVnode,
                (range->offset+address.raw()-range->begin)/4096,fresh_[index].physical))
            return VmmMapResult::InvalidAddress;
    }
    auto result = VmmTryMapPage(space_->pageTable, address, fresh_[index].physical, flags, tag, pid, accessible);
    if (result == VmmMapResult::Mapped) {
        if (range && (range->dumpFlags & MappingSecret) && range->kind!=MappingKind::Device)
            PmmRequireScrub(fresh_[index].physical);
        fresh_[index].published = true;
        fresh_[index].publishedAt = address;
        fresh_[index].publicationEpoch = lockEpoch_;
        // Population of a prepared leaf does not change topology/protection.
        // In particular, it must not invalidate a fault's adjacent-page snapshot.
        // The caller records any actual range/break metadata change separately.
    }
    return result;
}
void MappingTransaction::RollbackPublished() {
    if (!locked_) KernelPanic("mapping: rollback without mutation lock");
    for (uint64_t i = 0; i < freshCapacity_; ++i) {
        if (!fresh_[i].published || fresh_[i].settled) continue;
        if (fresh_[i].publicationEpoch != lockEpoch_)
            KernelPanic("mapping: rollback after dropping the publication lock");
        if (retiredCount_ == retiredCapacity_) KernelPanic("mapping: rollback capacity");
        auto old = VmmDetachOwnedPageIfMatches(space_->pageTable, fresh_[i].publishedAt, fresh_[i].physical).raw;
        if (old) {
            retired_[retiredCount_++] = {old, fresh_[i].managed};
            pendingFlush_.Cover(space_,fresh_[i].publishedAt.raw(),fresh_[i].publishedAt.raw()+4096);
            Changed();
        }
        fresh_[i].settled = true;
        // The original fresh ref transferred to the PTE. It either belongs to
        // this retirement record or to the writer that replaced that PTE.
    }
}
bool MappingTransaction::RetireBacking(void* backing, void (*release)(void*)) {
    if (!HoldBacking(backing,release)) return false;
    shootdown_ = true;shootdownAddress_=0;
    return true;
}
bool MappingTransaction::HoldBacking(void* backing, void (*release)(void*)) {
    if (!locked_ || !backing || !release || backingCount_ == backingCapacity_) return false;
    backings_[backingCount_++] = {backing,release}; return true;
}
bool MappingTransaction::RetireFrame(PhysicalAddress physical) {
    if (!locked_ || !physical || retiredCount_ == retiredCapacity_) return false;
    retired_[retiredCount_++] = {physical.raw(),true}; shootdown_ = true;shootdownAddress_=0; return true;
}
void MappingTransaction::RequireShootdown() {
    if (!locked_) KernelPanic("mapping: shootdown requested without lock");
    shootdown_ = true;shootdownAddress_=0;
}
void MappingTransaction::CoverMovedLeaves(uint64_t begin, uint64_t end) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: moved leaves without exclusive lock");
    pendingFlush_.Cover(space_,begin,end);
    shootdown_ = true;shootdownAddress_=0;
}
bool MappingTransaction::PrepareRanges(uint64_t nodes) {
    if (locked_) KernelPanic("mapping: range preparation under lock");
    return ranges_.Prepare(nodes);
}
bool MappingTransaction::RemoveMappingWithRetirer(uint64_t begin,uint64_t end,VmmRetireLeaf retire,void* context) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: external retirement without lock or in fault scope");
    if (!ranges_.CanReplace(space_->ranges,begin,end)) return false;
    uint64_t detached=0;
    if (!VmmDetachRange(space_->pageTable,begin,end,~uint64_t{0},retire,context,&detached)) return false;
    if (!ranges_.Replace(space_->ranges,begin,end)) KernelPanic("mapping: external retirement preflight changed");
    if(detached)pendingFlush_.Cover(space_,begin,end);
    Changed(detached!=0);return true;
}
bool MappingTransaction::ReplaceMapping(uint64_t begin, uint64_t end, const MappingRange* replacement,bool pageableRetirementPrepared) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: range replacement without lock or in fault scope");
    if(!pageableRetirementPrepared && !MappingRangeRemovalAllowed(space_->ranges,begin,end))return false;
    if (!ranges_.CanReplace(space_->ranges,begin,end,replacement)) return false;
    uint64_t detached = 0;
    const bool alreadyPending=shootdown_;
    if (!VmmDetachRange(space_->pageTable,begin,end,retiredCapacity_-retiredCount_,
                         CaptureDetachedLeaf,this,&detached)) return false;
    const uint64_t singlePage=detached==1 && !alreadyPending ? shootdownAddress_ : 0;
    if (!ranges_.Replace(space_->ranges,begin,end,replacement))
        KernelPanic("mapping: range preflight changed under lock");
    if(detached)pendingFlush_.Cover(space_,begin,end);
    Changed(detached != 0);
    if(detached)shootdownAddress_=singlePage;
    return true;
}
bool MappingTransaction::CanReplaceRange(uint64_t begin, uint64_t end, const MappingRange* replacement,bool pageableRetirementPrepared) const {
    if (!locked_) KernelPanic("mapping: range preflight without lock");
    if(!pageableRetirementPrepared && !MappingRangeRemovalAllowed(space_->ranges,begin,end))return false;
    return ranges_.CanReplace(space_->ranges,begin,end,replacement);
}
void MappingTransaction::CaptureDetachedLeaf(VirtualAddress address, VmmOwnedLeaf leaf, void* context) {
    auto* operation = static_cast<MappingTransaction*>(context);
    operation->retired_[operation->retiredCount_++] = {leaf.raw,!operation->Borrowed(address,leaf.raw)};
    operation->shootdownAddress_=address.raw();
}
bool MappingTransaction::RangeLeafCount(uint64_t begin, uint64_t end, uint64_t& count) const {
    if (!locked_) KernelPanic("mapping: range count without lock");
    if(faultScoped_ && (begin<faultBegin_ || end>faultEnd_)){count=0;return false;}
    return VmmCountRangeLeaves(space_->pageTable,begin,end,&count);
}
bool MappingTransaction::InsertRange(const MappingRange& range) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: range insertion without lock or in fault scope");
    if (!ranges_.Insert(space_->ranges,range)) return false;
    Changed(false); return true;
}
bool MappingTransaction::ExtendRange(uint64_t identity,uint64_t end) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: extension without lock or in fault scope");
    if (!ranges_.Extend(space_->ranges,identity,end)) return false;
    Changed(false);return true;
}
bool MappingTransaction::ProtectRange(uint64_t begin, uint64_t end, uint32_t protection) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: range protection without lock or in fault scope");
    if (!ranges_.Protect(space_->ranges,begin,end,protection)) return false;
    Changed(); return true;
}
bool MappingTransaction::GrowPageableMetadata(const MappingFaultSnapshot& snapshot,uint64_t end,MappingBacking* replacement) {
    if(!locked_ || faultScoped_)KernelPanic("mapping: pager growth outside full mutation gate");
    const auto& old=snapshot.range;
    if(old.kind!=MappingKind::Pageable || old.sharing!=MappingSharing::Private ||
       old.leafOwnership!=MappingLeafOwnership::Managed || !old.backing || !replacement || replacement->file ||
       replacement==old.backing || replacement->release!=old.backing->release || end<=old.end ||
       !ValidateMapping(snapshot,old.begin))return false;
    for(auto* node=MappingRangeFirstEndingAfter(space_->ranges,old.end);node && node->range.begin<end;node=node->next)
        if(node->range.end>old.end)return false;
    uint64_t leaves=0;
    if(!RangeLeafCount(old.end,end,leaves) || leaves)return false;
    MappingRange next=old;next.end=end;next.backing=replacement;next.offset=0;next.identity=0;
    if(!ranges_.CanReplace(space_->ranges,old.begin,end,&next) || !ranges_.Replace(space_->ranges,old.begin,end,&next))return false;
    Changed(false);return true;
}
bool MappingTransaction::PrivateLeaf(VirtualAddress address, uint64_t, void* context) {
    auto* operation = static_cast<MappingTransaction*>(context);
    const auto* range = MappingRangeFind(operation->space_->ranges,address.raw());
    return range && range->sharing == MappingSharing::Private && range->leafOwnership == MappingLeafOwnership::Managed;
}
bool MappingTransaction::ProtectMapping(uint64_t begin, uint64_t end, uint32_t protection) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: protection without lock or in fault scope");
    if (protection)for(auto* node=MappingRangeFirstEndingAfter(space_->ranges,begin);node && node->range.begin<end;node=node->next) {
        const auto& range=node->range;
        if(range.end>begin && range.backing && range.backing->file && range.backing->file->mappingError)return false;
    }
    if (!ranges_.CanProtect(space_->ranges,begin,end,protection)) return false;
    // This precedes every writable PTE, including hidden PROT_NONE leaves.
    // Conservative exposure after a later preflight failure is harmless; no
    // permission may be granted unless all affected file ranges are retained.
    if(protection&2)for(auto* node=MappingRangeFirstEndingAfter(space_->ranges,begin);node && node->range.begin<end;node=node->next) {
        const auto& range=node->range;
        if(range.end<=begin || range.kind!=MappingKind::File || range.sharing!=MappingSharing::Shared)continue;
        const auto left=range.begin>begin?range.begin:begin;
        const auto right=range.end<end?range.end:end;
        auto* backing=range.backing;
        if(!backing || !backing->file || !backing->fileVnode ||
           !FileObjectExposeRangeLocked(backing->file,backing->fileVnode,
                range.offset+left-range.begin,range.offset+right-range.begin))return false;
    }
    uint64_t touched=0;
    if (!VmmProtectRange(space_->pageTable,begin,end,protection,PrivateLeaf,this,&touched)) return false;
    if (!ranges_.Protect(space_->ranges,begin,end,protection)) KernelPanic("mapping: protection preflight changed under lock");
    const bool alreadyPending=shootdown_;
    Changed(touched!=0);
    if (touched==1 && !alreadyPending && end-begin==4096) shootdownAddress_=begin;
    return true;
}
bool MappingTransaction::GuardMapping(uint64_t begin, uint64_t end, bool install) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: guard without lock or in fault scope");
    if (!ranges_.CanSetForkFlags(space_->ranges,begin,end)) return false;
    // Leaves first, each range segment with its own target: ranges already
    // guarded keep PROT_NONE on install, and remove restores per-range saved
    // permissions. A failure here changes no range metadata.
    uint64_t touched=0;
    for (auto* node=MappingRangeFirstEndingAfter(space_->ranges,begin);node && node->range.begin<end;node=node->next) {
        const auto& range=node->range;
        const uint64_t left=range.begin>begin?range.begin:begin;
        const uint64_t right=range.end<end?range.end:end;
        const uint32_t target=install?0u:(range.guarded?uint32_t(range.guardProtection):uint32_t(range.protection));
        if (target==range.protection) continue;
        uint64_t segment=0;
        if (!VmmProtectRange(space_->pageTable,left,right,target,PrivateLeaf,this,&segment)) return false;
        touched+=segment;
    }
    if (!ranges_.SetGuard(space_->ranges,begin,end,install)) KernelPanic("mapping: guard preflight changed under lock");
    Changed(touched!=0);
    return true;
}
bool MappingTransaction::SetDumpExcluded(uint64_t begin,uint64_t end,bool exclude) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: dump policy without lock or in fault scope");
    if (!ranges_.SetDumpExcluded(space_->ranges,begin,end,exclude)) return false;
    Changed(false);
    return true;
}
bool MappingTransaction::SetForkFlags(uint64_t begin, uint64_t end, uint8_t mask, uint8_t bits) {
    if (!locked_ || faultScoped_) KernelPanic("mapping: fork policy without lock or in fault scope");
    if (!ranges_.SetForkFlags(space_->ranges,begin,end,mask,bits)) return false;
    Changed(false); return true;
}
static void ReleaseMappingBacking(void* backing) { MappingBackingUnref(static_cast<MappingBacking*>(backing)); }
bool MappingTransaction::CaptureMapping(uint64_t address, MappingFaultSnapshot& snapshot) {
    if (!locked_) KernelPanic("mapping: range snapshot without lock");
    if (!FaultScopeContains(address)) return false;
    const auto* range = MappingRangeFind(space_->ranges,address);
    if (!range) return false;
    if (range->backing) {
        if (!snapshotBacking_) { MappingBackingRef(range->backing);snapshotBacking_=range->backing; }
        else if (snapshotBacking_ != range->backing) {
            if (!HoldBacking(range->backing,ReleaseMappingBacking)) return false;
            MappingBackingRef(range->backing);
        }
    }
    snapshot = {*range,space_->identity,space_->generation,
        range->backing && range->backing->file ? range->backing->file->generation : 0}; return true;
}
bool MappingTransaction::CaptureRange(uint64_t address, uint32_t access, MappingFaultSnapshot& snapshot) {
    if (!locked_) KernelPanic("mapping: range snapshot without lock");
    if (!FaultScopeContains(address)) return false;
    const auto* range=MappingRangeFind(space_->ranges,address);
    if (!range || !access || (access & ~range->protection)) return false;
    return CaptureMapping(address,snapshot);
}
bool MappingTransaction::ValidateMapping(const MappingFaultSnapshot& snapshot, uint64_t address) const {
    if (!locked_) KernelPanic("mapping: range validation without lock");
    if (!FaultScopeContains(address)) return false;
    const auto& old = snapshot.range;
    // A scoped file fault only depends on this VMA and this inode's content.
    // A disjoint mmap or munmap must not invalidate its prepared page.
    const bool fileFault=faultScoped_ && old.kind==MappingKind::File && old.backing && old.backing->file;
    const bool deviceFault=faultScoped_ && old.kind==MappingKind::Device &&
        old.backing && old.backing->deviceFault;
    if (snapshot.addressSpaceIdentity != space_->identity ||
        (!fileFault && !deviceFault && snapshot.generation != space_->generation)) return false;
    const auto* range = MappingRangeFind(space_->ranges,address);
    return range && range->identity == old.identity && range->begin == old.begin && range->end == old.end &&
           range->offset == old.offset && range->backing == old.backing &&
           range->protection == old.protection && range->maximumProtection == old.maximumProtection &&
           range->kind == old.kind && range->sharing == old.sharing && range->leafOwnership == old.leafOwnership &&
           (!range->backing || !range->backing->file || range->backing->file->generation==snapshot.fileGeneration);
}
bool MappingTransaction::ValidateRange(const MappingFaultSnapshot& snapshot, uint64_t address, uint32_t access) const {
    return access && !(access & ~snapshot.range.protection) && ValidateMapping(snapshot,address);
}
MappingFaultCommit MappingTransaction::PublishFault(const MappingFaultSnapshot& snapshot, uint64_t index,
                                                    VirtualAddress address, uint32_t access, bool copyOnWrite,
                                                    const uint16_t* ownerOverride) {
    if (!ValidateRange(snapshot,address.raw(),access)) return MappingFaultCommit::Stale;
    if (snapshot.range.backing && snapshot.range.backing->file && snapshot.range.backing->file->mappingError)
        return MappingFaultCommit::Failed;
    if (copyOnWrite && (snapshot.range.sharing != MappingSharing::Private ||
        snapshot.range.leafOwnership != MappingLeafOwnership::Managed)) return MappingFaultCommit::Failed;
    uint64_t flags = VMM_USER;
    if (!(snapshot.range.protection & 4)) flags |= VMM_NO_EXEC;
    if (snapshot.range.protection & 2) flags |= copyOnWrite ? PTE_COW_BIT : VMM_WRITABLE;
    const bool borrowed = snapshot.range.leafOwnership == MappingLeafOwnership::Borrowed;
    if (index >= freshCapacity_ || fresh_[index].managed == borrowed) return MappingFaultCommit::Failed;
    MemTag tag = borrowed && snapshot.range.kind == MappingKind::Device ? MemTag::Device : MemTag::User;
    auto result = Publish(index,address,flags,tag,ownerOverride?*ownerOverride:space_->allocationPid);
    if (result == VmmMapResult::Mapped) return MappingFaultCommit::Mapped;
    if (result != VmmMapResult::Occupied) return MappingFaultCommit::Failed;
    const uint64_t leaf = VmmReadLeaf(space_->pageTable,address);
    if ((leaf & (VMM_PRESENT | VMM_USER)) != (VMM_PRESENT | VMM_USER) ||
        ((access & 4) && (leaf & VMM_NO_EXEC)) ||
        ((access & 2) && !(leaf & (VMM_WRITABLE | PTE_COW_BIT)))) return MappingFaultCommit::Failed;
    return MappingFaultCommit::Existing;
}
FileMappingInvalidation::FileMappingInvalidation(Process* actor, AddressSpaceState* space,
                                               MappingBacking* backing)
    : actor_(actor), space_(space), backing_(backing) {
    if (!actor || !space || space->kernel || !backing || !backing->file)
        KernelPanic("mapping: invalid target-file invalidation");
#ifndef BROOK_HOST_TEST
    if (actor != ProcessCurrent()) KernelPanic("mapping: invalid invalidation actor");
#endif
    SchedulerKernelRegionEnter(actor_);
    AddressSpaceRef(space_);MappingBackingRef(backing_);
    RequireTargetGate();
}
void FileMappingInvalidation::RequireTargetGate() const {
#ifndef BROOK_HOST_TEST
    auto* gate=&backing_->file->gate;
    if (!gate->locked || gate->owner!=actor_)
        KernelPanic("mapping: target file gate not owned");
#endif
}
FileMappingInvalidation::~FileMappingInvalidation() {
    Acknowledge();
    for (uint64_t i=0;i<count_;++i)
        if (leaves_[i].managed) PmmUnrefPage(VmmLeafPhysical(leaves_[i].raw));
    for (uint64_t i=0;i<boundaryCount_;++i)
        if (boundaries_[i]) PmmUnrefPage(boundaries_[i]);
    kfree(boundaries_);
    kfree(leaves_);MappingBackingUnref(backing_);AddressSpaceUnref(space_);
    SchedulerKernelRegionLeave(actor_);
}
bool FileMappingInvalidation::Prepare(uint64_t leafCapacity) {
    if (locked_ || prepared_) KernelPanic("mapping: invalid target retirement preparation");
    prepared_=true;
    leaves_=static_cast<Leaf*>(AllocateRecords(leafCapacity,sizeof(Leaf)));
    capacity_=leaves_?leafCapacity:0;
    return !leafCapacity || leaves_;
}
bool FileMappingInvalidation::PreparePrivateRestore() {
    RequireTargetGate();
    if (!prepared_ || locked_ || count_ || acknowledged_ || restoreRequested_)
        KernelPanic("mapping: invalid private restore preparation");
    restoreRequested_=true;
    uint64_t needed=0;
    LockTargetFileAlreadyHeld();
    for (auto* node=space_->ranges.head;node;node=node->next) {
        const auto& range=node->range;
        if (!range.backing || range.backing->file!=backing_->file ||
            range.sharing!=MappingSharing::Private || range.leafOwnership!=MappingLeafOwnership::Managed) continue;
        uint64_t leaves=0;
        if (!VmmCountRangeLeaves(space_->pageTable,range.begin,range.end,&leaves))
            KernelPanic("mapping: invalid private restore range");
        // Any resulting EOF can intersect at most one populated page per
        // range. Reserve by sparse range count, never by virtual-page count.
        if (leaves) ++needed;
    }
    Unlock();
    if (needed>capacity_) return false;
    boundaries_=static_cast<PhysicalAddress*>(AllocateRecords(needed,sizeof(PhysicalAddress)));
    if (needed && !boundaries_) return false;
    for (;boundaryCount_<needed;++boundaryCount_) {
        boundaries_[boundaryCount_]=PmmAllocPage(MemTag::User,space_->allocationPid);
        if (!boundaries_[boundaryCount_]) return false;
    }
    restorePrepared_=true;return true;
}
void FileMappingInvalidation::Acknowledge() {
    RequireTargetGate();Unlock();
    if (shootdown_) {
        TlbShootdownFull(space_->pageTable.pml4.raw(),space_->tlbCpuMask);
        shootdown_=false;
    }
    pendingFlush_.Complete();
    acknowledged_=true;
}
void FileMappingInvalidation::LockTargetFileAlreadyHeld() {
    if (locked_) KernelPanic("mapping: recursive target AS lock");
    RequireTargetGate();KRwLockWriteLock(&space_->mutation);locked_=true;
}
void FileMappingInvalidation::Unlock() {
    if (locked_) { locked_=false;KRwLockWriteUnlock(&space_->mutation); }
}
static bool FileInterval(const MappingRange& range,FileObject* file,uint64_t begin,uint64_t end,
                         uint64_t& virtualBegin,uint64_t& virtualEnd) {
    if (!range.backing || range.backing->file!=file) return false;
    const uint64_t rangeEnd=range.offset+(range.end-range.begin);
    if (begin>=rangeEnd || end<=range.offset) return false;
    const uint64_t overlapBegin=begin>range.offset?begin:range.offset;
    const uint64_t overlapEnd=end<rangeEnd?end:rangeEnd;
    virtualBegin=range.begin+(overlapBegin-range.offset);
    virtualEnd=range.begin+(overlapEnd-range.offset);
    return true;
}
bool FileMappingInvalidation::Count(uint64_t begin,uint64_t end,uint64_t& count) const {
    if (!locked_) KernelPanic("mapping: target count without AS lock");
    RequireTargetGate();count=0;
    if (begin>=end || ((begin|end)&4095)) return false;
    for (auto* node=space_->ranges.head;node;node=node->next) {
        uint64_t first,last,leaves=0;
        if (!FileInterval(node->range,backing_->file,begin,end,first,last)) continue;
        if (!VmmCountRangeLeaves(space_->pageTable,first,last,&leaves) || leaves>~uint64_t{0}-count)
            return false;
        count+=leaves;
    }
    return true;
}
void FileMappingInvalidation::Capture(VirtualAddress address,VmmOwnedLeaf leaf,void* opaque) {
    const auto raw=leaf.raw;
    auto* job=static_cast<FileMappingInvalidation*>(opaque);
    const auto* range=MappingRangeFind(job->space_->ranges,address.raw());
    if (!range || !range->backing || range->backing->file!=job->backing_->file || job->count_==job->capacity_)
        KernelPanic("mapping: invalid target retirement capture");
    const uint64_t offset=range->offset+address.raw()-range->begin;
    const bool managed=range->leafOwnership==MappingLeafOwnership::Managed;
    const bool privateData=managed && range->sharing==MappingSharing::Private &&
        !FileObjectIsCanonicalLocked(job->backing_->file,offset/4096,VmmLeafPhysical(raw));
    job->leaves_[job->count_++]={address.raw(),offset,raw,leaf.owner,managed,privateData};
}
bool FileMappingInvalidation::Detach(uint64_t begin,uint64_t end) {
    uint64_t needed=0;
    if (!prepared_ || acknowledged_ || (restoreRequested_ && !restorePrepared_) ||
        !Count(begin,end,needed) || needed>capacity_-count_) return false;
    if (!needed) return true;
    if (space_->generation==~uint64_t{0}) KernelPanic("mapping: generation exhausted");
    for (auto* node=space_->ranges.head;node;node=node->next) {
        uint64_t first,last,detached=0;
        if (!FileInterval(node->range,backing_->file,begin,end,first,last)) continue;
        if (!VmmDetachRange(space_->pageTable,first,last,capacity_-count_,Capture,this,&detached))
            KernelPanic("mapping: target detach changed after preflight");
        if(detached)pendingFlush_.Cover(space_,first,last);
    }
    ++space_->generation;shootdown_=true;return true;
}
bool FileMappingInvalidation::RestorePrivate(uint64_t validPrefix) {
    RequireTargetGate();
    if(backing_->file->privateValidPrefix<validPrefix)validPrefix=backing_->file->privateValidPrefix;
    return Restore(false,validPrefix);
}
bool FileMappingInvalidation::RestoreAll() { return Restore(true,0); }
bool FileMappingInvalidation::QuarantinePrivate() { return Restore(false,~uint64_t{0},true); }
bool FileMappingInvalidation::Restore(bool all,uint64_t validPrefix,bool quarantine) {
    RequireTargetGate();
    const bool recovering=backing_->file->mappingError!=0;
    if (!locked_ || !acknowledged_ || (!all && !quarantine && !restorePrepared_) || restored_ ||
        (quarantine && !recovering) || (all && recovering)) return false;
    // File gate excludes range changes and leaf publication for this inode.
    // Validate every destination before restoring the first reference.
    uint64_t restoring=0,boundaries=0;
    for (uint64_t i=0;i<count_;++i) {
        const auto& leaf=leaves_[i];
        if (!all && (!leaf.privateData || leaf.offset>=validPrefix)) continue;
        const auto* range=MappingRangeFind(space_->ranges,leaf.address);
        if (!range || !range->backing || range->backing->file!=backing_->file ||
            (range->leafOwnership==MappingLeafOwnership::Managed)!=leaf.managed ||
            (!all && range->sharing!=MappingSharing::Private) ||
            range->offset+leaf.address-range->begin!=leaf.offset ||
            VmmReadLeaf(space_->pageTable,VirtualAddress(leaf.address)))
            KernelPanic("mapping: private restore destination changed");
        ++restoring;
        if (!all && !quarantine && validPrefix-leaf.offset<4096) ++boundaries;
    }
    if (boundaries>boundaryCount_) KernelPanic("mapping: unprepared private boundary");
    if (restoring && space_->generation==~uint64_t{0}) KernelPanic("mapping: generation exhausted");
    uint64_t boundary=0;
    for (uint64_t i=0;i<count_;++i) {
        auto& leaf=leaves_[i];
        if (!all && (!leaf.privateData || leaf.offset>=validPrefix)) continue;
        PhysicalAddress physical=VmmLeafPhysical(leaf.raw);
        const bool copy=!all && !quarantine && validPrefix-leaf.offset<4096;
        if (copy) {
            physical=boundaries_[boundary];
            const uint64_t prefix=validPrefix-leaf.offset;
            auto* bytes=reinterpret_cast<uint8_t*>(PhysToVirt(physical).raw());
            memcpy(bytes,reinterpret_cast<void*>(PhysToVirt(VmmLeafPhysical(leaf.raw)).raw()),prefix);
            memset(bytes+prefix,0,4096-prefix);
        }
        const uint64_t flags=leaf.raw&(0xffULL|VMM_NO_EXEC|PTE_COW_BIT);
        const auto tag=static_cast<MemTag>((leaf.raw&PTE_TAG_MASK)>>PTE_TAG_SHIFT);
        // Quarantine hides an otherwise accessible private leaf. Metadata still
        // distinguishes true PROT_NONE from those temporarily hidden leaves.
        const auto* range=MappingRangeFind(space_->ranges,leaf.address);
        const bool accessible=!quarantine && (recovering?range->protection!=0:(leaf.raw&VMM_PRESENT)!=0);
        if (VmmTryMapPage(space_->pageTable,VirtualAddress(leaf.address),physical,flags,tag,leaf.owner,
                         accessible)!=VmmMapResult::Mapped)
            KernelPanic("mapping: prepared private restore failed");
        if (copy) boundaries_[boundary++]=PhysicalAddress{};
        else leaf.managed=false; // detached reference transferred back to PTE
    }
    if (restoring) ++space_->generation;
    restored_=true;return true;
}

}
