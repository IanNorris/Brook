// Included after mapping/key and target-AS helpers in syscall.cpp. No mapping
// fault, sleeping lock acquisition or scheduler wake may occur under futexLock.
static PiWaitGraph<MAX_PROCESSES> g_piGraph;
static Process* g_piPins[MAX_PROCESSES];
static uint8_t g_piPublishedRank[MAX_PROCESSES];
struct PiWaitAddress { uint64_t address, operation; };
static PiWaitAddress g_piWaitAddress[MAX_PROCESSES];
static constexpr uint32_t PiTidMask=0x3fffffff,PiWaiters=0x80000000,PiDied=0x40000000;

static PiIdentity PiId(const Process* proc) { return {proc->pid,proc->incarnation}; }
static bool PiFutexQueued(uint64_t domain,uint64_t offset) {return g_piGraph.HasKey({domain,offset});}

static bool PiPin(Process* proc)
{
    if(!proc || proc->pid>=MAX_PROCESSES)return false;
    auto*& slot=g_piPins[proc->pid];
    if(slot)return slot==proc && slot->incarnation==proc->incarnation;
    ProcessRef(proc);slot=proc;g_piPublishedRank[proc->pid]=255;
    return true;
}

// Each referenced task has one process pin, independent of the number of
// graph edges. Withdraw scheduler donation before releasing the last pin.
// readyLock never acquires futexLock; process cancellation runs outside it.
static void PiSyncPins()
{
    for(unsigned pid=0;pid<MAX_PROCESSES;++pid) {
        auto* proc=g_piPins[pid];if(!proc)continue;
        const auto rank=g_piGraph.Donation(PiId(proc));
        if(rank!=g_piPublishedRank[pid]) {
            SchedulerSetPiDonation(proc,rank);g_piPublishedRank[pid]=rank;
        }
        if(!g_piGraph.TaskAt(pid).references) {g_piPins[pid]=nullptr;ProcessUnref(proc);}
    }
}
void FutexRefreshTaskPriority(Process* task)
{
    const auto flags = IrqSpinLockAcquire(&g_futexLock);
    if (g_piGraph.SetBase(PiId(task), SchedulerUserPiRank(task))) PiSyncPins();
    IrqSpinLockRelease(&g_futexLock, flags);
}

static bool PiOrdinaryQueued(PiKey key)
{
    for(auto* node=g_futexBuckets[FutexHash(key.domain,key.offset)];node;node=node->next)
        if(node->owner==key.domain && node->uaddr==key.offset)return true;
    return false;
}
static int PiGraphError(PiGraphResult result)
{
    if(result==PiGraphResult::Deadlock)return -35; // EDEADLK
    if(result==PiGraphResult::Busy)return -EAGAIN;
    return -EINVAL;
}

static bool PiTaskTerminated(const Process* proc)
{
    return __atomic_load_n(reinterpret_cast<const uint8_t*>(&proc->state),__ATOMIC_ACQUIRE)
        == static_cast<uint8_t>(ProcessState::Terminated);
}

// Under futexLock. Once cleanup starts, all grants either precede the
// outgoing-node retirement or must skip that waiter.
static const PiWaitGraph<MAX_PROCESSES>::Node* PiNextLive(PiKey key,PiIdentity owner)
{
    bool retired=false;
    const PiWaitGraph<MAX_PROCESSES>::Node* next;
    while((next=g_piGraph.Next(key,owner))) {
        const auto* candidate=g_piPins[next->waiter.pid];
        if(__atomic_load_n(&candidate->robustExitState,__ATOMIC_ACQUIRE)==0 &&
           !PiTaskTerminated(candidate))
            break;
        retired|=g_piGraph.Retire(next->waiter);
    }
    if(retired)PiSyncPins();
    return next;
}

static void PiFutexCancelProcess(Process* proc)
{
    if(!proc)return;
    const auto flags=IrqSpinLockAcquire(&g_futexLock);
    if(g_piGraph.Retire(PiId(proc)))PiSyncPins();
    IrqSpinLockRelease(&g_futexLock,flags);
}

// Must run with a mapping transaction held, after writable prefault. Access the
// physical alias: cleanup may be executing in a different address space.
static uint32_t* PiMappedWord(AddressSpaceState* space,uint64_t address, bool* faultable=nullptr)
{
    const auto* range=MappingRangeFind(space->ranges,address);
    if(!range || range->kind==MappingKind::Device || (range->protection&3)!=3 ||
       range->end-address<4)return nullptr;
    const auto leaf=VmmReadLeaf(space->pageTable,VirtualAddress(address));
    if((leaf&(VMM_PRESENT|VMM_USER|VMM_WRITABLE))!=(VMM_PRESENT|VMM_USER|VMM_WRITABLE)) {
        if(faultable) *faultable=!(leaf&VMM_PRESENT) ||
            ((leaf&(VMM_USER|PTE_COW_BIT))==(VMM_USER|PTE_COW_BIT) &&
             range->sharing==MappingSharing::Private &&
             range->leafOwnership==MappingLeafOwnership::Managed);
        return nullptr;
    }
    const auto physical=VmmVirtToPhys(space->pageTable,VirtualAddress(address));
    return physical?reinterpret_cast<uint32_t*>(PhysToVirt(physical).raw()):nullptr;
}

// A sibling fork can restore CoW after prefault returns. Inspect the PTE
// with the mapping lock held, then retry preparation outside both locks.
static int PiLockUserWord(Process* actor, AddressSpaceState* space, uint64_t address,
                          MappingTransaction& mapping, uint32_t*& word,
                          const char*& stage, bool testAdmission=false)
{
    for(unsigned attempt=0;attempt<8;++attempt) {
        const bool prepared=RobustEnsurePage(actor,space,address,3);
        stage=prepared?"word-revalidate":"word-prefault";
        if(prepared && testAdmission &&
           !MappingFaultTestBarrier(space,address&~uint64_t{4095},5))return -EFAULT;
        if(!mapping.LockFaultRange(address))return -ENOMEM;
        bool faultable=false;
        word=PiMappedWord(space,address,&faultable);
        if(word)return 0;
        mapping.Unlock();
        if(!prepared || !faultable)return -EFAULT;
    }
    return -EAGAIN;
}

struct PiUnlockObservation {
    uint32_t word=0;
    bool observed=false;
    const char* stage=nullptr;
};

static int64_t PiFutexOperation(uint64_t address,uint64_t operation,int op,uint64_t timeout,
                                PiUnlockObservation& unlock, WaitStatsCall& stat)
{
    auto* proc=ProcessCurrent();if(!proc || !proc->addressSpace)return -ENOSYS;
    if((operation&FUTEX_CLOCK_REALTIME) && op!=FUTEX_LOCK_PI2)return -ENOSYS;
    if(address&3)return -EINVAL;
    if(!UserBufferWritable(address,4) || !UserBufferReadable(address,4)) {
        unlock.stage="access-check";
        return -EFAULT;
    }
    FutexWaitDeadline deadline{};
    if(op!=FUTEX_UNLOCK_PI && op!=FUTEX_TRYLOCK_PI && timeout) {
        timespec request{};uint64_t value=0;
        if(!CopyFromUser(&request,timeout,sizeof(request))) {
            unlock.stage="timeout-copy";
            return -EFAULT;
        }
        if(!FutexTimeoutNanoseconds(request.tv_sec,request.tv_nsec,&value))return -EINVAL;
        const unsigned clock=op==FUTEX_LOCK_PI || (operation&FUTEX_CLOCK_REALTIME)?0:1;
        const uint64_t now = ClockNowNs(clock);
        if(!FutexMakeDeadline(false,value,now,clock,&deadline))return -EINVAL;
        stat.Absolute(value, now);
    } else {
        stat.Indefinite();
    }
    const auto* view = ProcessPidView(proc);
    const uint32_t callerTid = ProcessVisibleTid(proc, view);
    PiKey key{};
    Process* wake=nullptr;
    int64_t result=0;
    bool queued=false;
    bool restoreIrqs=false;
    // Retry transient owner-exit and first-contender races outside every
    // publication lock. Never expose EAGAIN/EINVAL for valid blocking PI lock
    // admission: pthread callers expect either ownership or a defined error.
    for(;;) {
        {
            MappingTransaction mapping(proc,proc->addressSpace);
            uint32_t* word=nullptr;
            const char* stage=nullptr;
            if(const int error=PiLockUserWord(proc,proc->addressSpace,address,mapping,word,stage,true)) {
                unlock.stage=stage;
                return error;
            }
            if(int error=FutexMappedKey(proc,address,operation,
                MappingRangeFind(proc->addressSpace->ranges,address),key.domain,key.offset))return error;
            const auto flags=IrqSpinLockAcquire(&g_futexLock);
            uint32_t observed=__atomic_load_n(word,__ATOMIC_ACQUIRE);
            if(PiOrdinaryQueued(key))result=-EINVAL;
            else if(op==FUTEX_UNLOCK_PI) {
                if((observed&PiTidMask)!=callerTid) {
                    unlock={observed,true};
                    result=-EPERM;
                }
                else {
                    const auto* next=PiNextLive(key,PiId(proc));
                    const uint32_t replacement=next?(PiWaiters|ProcessVisibleTid(g_piPins[next->waiter.pid], view)):0;
                    if(!next && g_piGraph.HasKey(key))result=-EINVAL;
                    else if(!__atomic_compare_exchange_n(word,&observed,replacement,false,
                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))result=-EAGAIN;
                    else {
                        result=0;
                        if(next) {
                            const auto successor=next->waiter;
                            wake=g_piPins[successor.pid];ProcessRef(wake);
                            (void)g_piGraph.Handoff(key,PiId(proc),successor);
                            PiSyncPins();
                        }
                    }
                }
            } else if((observed&PiTidMask)==callerTid)result=-35;
            else if(!(observed&PiTidMask)) {
                if(g_piGraph.HasKey(key))result=(observed&PiDied)?-EAGAIN:-EINVAL;
                else {
                    const uint32_t replacement=(observed&PiDied)|callerTid;
                    result=__atomic_compare_exchange_n(word,&observed,replacement,false,
                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)?0:-EAGAIN;
                }
            } else if(op==FUTEX_TRYLOCK_PI)result=-EAGAIN;
            else if(deadline.expired(ClockNowNs(deadline.clockId)))result=-ETIMEDOUT;
            else {
                const uint32_t tid=observed&PiTidMask;
                // The registry pin precedes publishing this identity into the
                // graph. A terminating owner is retried after its exit cleanup.
                auto* owner=SchedulerFindVisibleProcessReference(view,tid);
                // Userspace can release an uncontended lock while the
                // registry lookup runs. Report ESRCH only for a stable word.
                const auto missingOwner=[&] {
                    return __atomic_load_n(word,__ATOMIC_ACQUIRE)==observed?-ESRCH:-EAGAIN;
                };
                const auto exitState=owner?__atomic_load_n(&owner->robustExitState,__ATOMIC_ACQUIRE):0;
                if(!owner)result=missingOwner();
                else if(owner->isKernelThread)result=-EPERM;
                else if(!(key.domain>>63) && owner->addressSpace!=proc->addressSpace)result=-EPERM;
                // A shared PI word has one owner number. Only attach waiters
                // whose active view encodes that number the same way.
                else if(ProcessPidView(owner)!=view)result=-18; // EXDEV
                else if(exitState>=3)result=missingOwner();
                else if(exitState || PiTaskTerminated(owner))
                    result=-EAGAIN;
                else {
                    uint32_t expected=observed;
                    if(!__atomic_compare_exchange_n(word,&expected,observed|PiWaiters,false,
                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))result=-EAGAIN;
                    else if(!PiPin(proc) || !PiPin(owner))result=-EINVAL;
                    else {
                        const auto admitted=g_piGraph.Enqueue(key,PiId(proc),SchedulerUserPiRank(proc),
                            PiId(owner),SchedulerUserPiRank(owner));
                        if(admitted!=PiGraphResult::Ok)result=PiGraphError(admitted);
                        else {
                            g_piWaitAddress[proc->pid]={address,operation};
                            __atomic_store_n(&proc->pendingWakeup,0,__ATOMIC_RELEASE);
                            proc->wakeupTick=deadline.wakeupTick(ClockNowNs(deadline.clockId),ApicTickCount());
                            queued=true;
                        }
                    }
                    PiSyncPins();
                }
                ProcessUnref(owner);
            }
            // Transfer the wake's pin out while keeping IRQs off until both
            // mapping locks and the temporary reference have been released.
            restoreIrqs=(flags&0x200)!=0;
            IrqSpinLockRelease(&g_futexLock,wake?(flags&~uint64_t{0x200}):flags);
        }
        if(wake) {
            WakeProcess(wake);SchedulerReleaseWaitReference(wake);wake=nullptr;
            if(restoreIrqs) __asm__ volatile("sti" ::: "memory");
        }
        if(queued || result!=-EAGAIN || op==FUTEX_TRYLOCK_PI)break;
        if(op==FUTEX_UNLOCK_PI)continue;
        if(HasPendingSignals())return SignalRestartNoIntr;
        if(deadline.expired(ClockNowNs(deadline.clockId)))return -ETIMEDOUT;
        SchedulerSleepMs(1);
    }
    if (!queued) {
        if (!result) stat.ReadyWithoutQueue();
        return result;
    }
    for(;;) {
        SchedulerBlockInterruptible(proc);
        const bool interrupted=HasPendingSignals() || proc->terminalPending;
        const bool expired=deadline.expired(ClockNowNs(deadline.clockId));
        const auto flags=IrqSpinLockAcquire(&g_futexLock);
        if(interrupted || expired)(void)g_piGraph.Cancel(PiId(proc),interrupted?SignalRestartNoIntr:-ETIMEDOUT);
        int completion=0;
        if(g_piGraph.Consume(PiId(proc),&completion)) {
            PiSyncPins();IrqSpinLockRelease(&g_futexLock,flags);
            if(completion==-EFAULT)unlock.stage="owner-exit";
            return completion;
        }
        // Spurious wakeups never report ownership. The existing node remains
        // linked across timer-hint rearming, closing the lost-wakeup interval.
        proc->wakeupTick=deadline.wakeupTick(ClockNowNs(deadline.clockId),ApicTickCount());
        PiSyncPins();IrqSpinLockRelease(&g_futexLock,flags);
    }
}

// Exit/exec cleanup runs in a protected worker before target AS retirement.
// Each attempt pins a waiter AS and resolves its word without holding the
// graph lock; key, identity and selected successor are then revalidated.
static void PiFutexOwnerExit(Process* target)
{
    auto* actor=ProcessCurrent();if(!actor || !target)return;
    for(unsigned attempt=0;attempt<MAX_PROCESSES;++attempt) {
        Process* waiter=nullptr;PiKey key{};PiWaitAddress user{};
        uint64_t sequence=0;
        {
            const auto flags=IrqSpinLockAcquire(&g_futexLock);
            const auto* owned=g_piGraph.FirstOwnedBy(PiId(target));
            if(!owned) {
                IrqSpinLockRelease(&g_futexLock,flags);
                break;
            }
            key=owned->key;
            if(const auto* next=PiNextLive(key,PiId(target))) {
                waiter=g_piPins[next->waiter.pid];ProcessRef(waiter);user=g_piWaitAddress[waiter->pid];
                sequence=next->sequence;
            }
            IrqSpinLockRelease(&g_futexLock,flags);
        }
        if(!waiter)continue;
        bool exists=false;
        auto* space=SchedulerReferenceProcessAddressSpace(waiter->pid,waiter->incarnation,&exists);
        if(!space) {
            const auto flags=IrqSpinLockAcquire(&g_futexLock);
            const auto* node=g_piGraph.Get(PiId(waiter));
            const bool wake=node && node->sequence==sequence && node->state==PiWaitState::Waiting &&
                node->key==key && node->owner==PiId(target) &&
                g_piGraph.Cancel(PiId(waiter),-EFAULT);
            PiSyncPins();IrqSpinLockRelease(&g_futexLock,flags);
            if(wake)WakeProcess(waiter);
            ProcessUnref(waiter);continue;
        }
        bool wake=false;
        {
            MappingTransaction mapping(actor,space);
            uint32_t* word=nullptr;
            const char* stage=nullptr;
            const int prepare=PiLockUserWord(actor,space,user.address,mapping,word,stage);
            if(prepare==-EAGAIN) {
                AddressSpaceUnref(space);
                ProcessUnref(waiter);
                continue;
            }
            uint64_t domain=0,offset=0;
            const bool readable=word && !FutexMappedKey(waiter,user.address,user.operation,
                MappingRangeFind(space->ranges,user.address),domain,offset) && key==PiKey{domain,offset};
            const auto flags=IrqSpinLockAcquire(&g_futexLock);
            const auto* next=PiNextLive(key,PiId(target));
            if(next && next->waiter==PiId(waiter) && next->sequence==sequence) {
                uint32_t observed=readable?__atomic_load_n(word,__ATOMIC_ACQUIRE):0;
                const bool owned=(observed&PiTidMask)==ProcessVisibleTid(target, ProcessPidView(target));
                const bool robustDied=!(observed&PiTidMask) && (observed&PiDied);
                if(!readable || (!owned && !robustDied)) {
                    wake=g_piGraph.Cancel(PiId(waiter),readable?-EINVAL:-EFAULT);
                } else {
                    const uint32_t replacement=PiDied|PiWaiters|ProcessVisibleTid(waiter, ProcessPidView(waiter));
                    if(__atomic_compare_exchange_n(word,&observed,replacement,false,
                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                        wake=g_piGraph.Handoff(key,PiId(target),PiId(waiter))==PiGraphResult::Ok;
                    }
                }
                PiSyncPins();
            }
            IrqSpinLockRelease(&g_futexLock,flags);
        }
        if(wake)WakeProcess(waiter);
        AddressSpaceUnref(space);ProcessUnref(waiter);
    }
    // A malicious/churning user word can defeat every bounded CAS attempt.
    // Retiring the owner must still release all graph pins and waiters; never
    // leave an unserviceable dependency after robustExitState becomes complete.
    for(unsigned remaining=0;remaining<MAX_PROCESSES;++remaining) {
        const auto flags=IrqSpinLockAcquire(&g_futexLock);
        const auto* node=g_piGraph.FirstOwnedBy(PiId(target));
        if(!node) {IrqSpinLockRelease(&g_futexLock,flags);break;}
        auto* waiter=g_piPins[node->waiter.pid];ProcessRef(waiter);
        (void)g_piGraph.Cancel(PiId(waiter),-EINVAL);PiSyncPins();
        IrqSpinLockRelease(&g_futexLock,flags);
        WakeProcess(waiter);ProcessUnref(waiter);
    }
}
