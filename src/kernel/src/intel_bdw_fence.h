#pragma once
#include <stdint.h>
#include "memory/heap.h"
#ifndef BROOK_HOST_TEST
#include "apic.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "profiler.h"
#endif
#include "sync/kmutex.h"
#include "intel_bdw_wait_queue.h"
namespace brook {
// One immutable fence identity: state changes exactly once. A sync object may
// replace its current fence without changing references held by queued work.
struct BdwFence {uint32_t references,state,dependencyDepth,resolved,orderedPredecessor,isTimeline;BdwFence* predecessor;BdwFence* dependency;BdwFence* reapNext;uint64_t point, signalNs, resolvedNs;
    // dma_fence_set_error: a *completed* (state 1) fence whose producer was torn down (its
    // context died: -ESRCH queued and never run, -ENODEV killed on the GPU). Waiters and
    // dependent jobs treat it as signalled, as upstream DRM does; only the producer's own
    // checks and diagnostics read it. 0 for an ordinary completion. Written before state.
    int32_t error;
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_HOST_TEST)
    uint64_t traceId;
#endif
}; // pending=0, complete=1, failed=2, publishing=3
inline uint64_t BdwFenceClockNs(){
#ifndef BROOK_HOST_TEST
    const uint64_t now=ElapsedClockNs();
    return now?now:1;
#else
    return 0;
#endif
}
// Traversal and final release are iterative, including secondary dependencies.
inline BdwFence* BdwFenceCreate(bool completed=false,BdwFence* predecessor=nullptr,uint64_t point=0,BdwFence* dependency=nullptr,uint64_t signalNs=0,bool synthetic=false){
    const uint32_t predDepth=predecessor?predecessor->dependencyDepth:0;
    if(dependency && dependency->dependencyDepth==~uint32_t{0})return nullptr;
    const uint32_t depDepth=dependency?dependency->dependencyDepth+1:0;
    const uint32_t depth=predDepth>depDepth?predDepth:depDepth;
    auto* f=static_cast<BdwFence*>(kmalloc(sizeof(BdwFence)));if(!f)return nullptr;
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_HOST_TEST)
    static uint64_t serial;
    f->traceId=__atomic_add_fetch(&serial,1,__ATOMIC_RELAXED);
#endif
    f->references=1;f->state=completed?1:0;f->dependencyDepth=depth;f->resolved=0;f->error=0;
    f->signalNs=completed && !predecessor && !dependency && !synthetic?(signalNs?signalNs:BdwFenceClockNs()):0;
    f->resolvedNs=0;
    f->orderedPredecessor=0;f->isTimeline=0;
    f->predecessor=predecessor;f->dependency=dependency;f->reapNext=nullptr;f->point=point;
    if(predecessor)__atomic_fetch_add(&predecessor->references,1,__ATOMIC_RELAXED);
    if(dependency)__atomic_fetch_add(&dependency->references,1,__ATOMIC_RELAXED);
    return f;
}
inline void BdwFenceRef(BdwFence* f){if(f)__atomic_fetch_add(&f->references,1,__ATOMIC_RELAXED);}
inline void BdwFenceUnref(BdwFence* f){
    BdwFence* pending=nullptr;
    auto drop=[&](BdwFence* node){if(node && __atomic_fetch_sub(&node->references,1,__ATOMIC_ACQ_REL)==1){node->reapNext=pending;pending=node;}};
    drop(f);
    while(pending){auto* node=pending;pending=node->reapNext;drop(node->predecessor);drop(node->dependency);kfree(node);}
}
inline uint32_t BdwFenceState(const BdwFence* f,uint64_t* timestamp=nullptr){
    if(timestamp)*timestamp=0;
    if(!f)return 0;
    auto* root=const_cast<BdwFence*>(f);
    bool failed=false;
    uint64_t latest=0;
    const auto cached=__atomic_load_n(&root->resolved,__ATOMIC_ACQUIRE);
    if(cached){
        if(timestamp)*timestamp=__atomic_load_n(&root->resolvedNs,__ATOMIC_RELAXED);
        return cached;
    }
    struct Frame {const BdwFence* resume;BdwFence* dependency;bool failed;uint64_t latest;};
    Frame local[64];Frame* stack=local;const uint64_t capacity=uint64_t(root->dependencyDepth)+1;
    if(capacity>64){stack=static_cast<Frame*>(kmalloc(capacity*sizeof(*stack)));if(!stack)return 0;}
    uint64_t used=0;uint32_t result=0;
    while(f || used){
        if(!f){
            const auto frame=stack[--used];
            __atomic_store_n(&frame.dependency->resolvedNs,latest,__ATOMIC_RELAXED);
            __atomic_store_n(&frame.dependency->resolved,failed?2u:1u,__ATOMIC_RELEASE);
            failed=failed || frame.failed;
            if(frame.latest>latest)latest=frame.latest;
            f=frame.resume;continue;
        }
        const auto state=__atomic_load_n(&f->state,__ATOMIC_ACQUIRE);
        const auto resolved=__atomic_load_n(&f->resolved,__ATOMIC_ACQUIRE);
        if(resolved){
            if(resolved==2)failed=true;
            const auto at=__atomic_load_n(&f->resolvedNs,__ATOMIC_RELAXED);
            if(at>latest)latest=at;
            f=nullptr;continue;
        }
        if(!state || state==3)goto done;
        if(state==2)failed=true;
        if(f->signalNs>latest)latest=f->signalNs;
        if(f->dependency){
            stack[used++]={f->predecessor,f->dependency,failed,latest};
            failed=false;latest=0;f=f->dependency;
        }else f=f->predecessor;
    }
    result=failed?2:1;
    __atomic_store_n(&root->resolvedNs,latest,__ATOMIC_RELAXED);
    __atomic_store_n(&root->resolved,result,__ATOMIC_RELEASE);
    if(timestamp)*timestamp=latest;
done:
    if(stack!=local)kfree(stack);
    return result;
}
// Preserve the resolved dependency timestamp for waits that userspace
// actually observes. Signal age is in ns; the event's own time is trace TSC.
inline uint32_t BdwFenceObservedState(const BdwFence* f)
{
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_HOST_TEST)
    if (f && ProfilerFrameTraceWatchesClient()) {
        uint64_t signal = 0;
        const uint32_t state = BdwFenceState(f, &signal);
        if (state && signal) {
            const uint64_t now = BdwFenceClockNs();
            if (now >= signal) ProfilerTraceCurrentWait(FrameFenceObserved, f->traceId, now - signal);
        }
        return state;
    }
#endif
    return BdwFenceState(f);
}

inline bool BdwFenceComplete(BdwFence* f,bool success,uint64_t signalNs=0){
    if(!f)return false;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&f->state,&expected,3,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return false;
    f->signalNs=signalNs?signalNs:BdwFenceClockNs();
    __atomic_store_n(&f->state,success?1u:2u,__ATOMIC_RELEASE);
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_HOST_TEST)
    ProfilerTraceFencePublished(f->traceId, success ? 1u : 2u);
    BdwGpuFenceSignalled(f->traceId);
#else
    BdwGpuFenceSignalled();
#endif
    // Woken waiters re-check state after publication.
    return true;
}
// Signal `f` with an error (upstream dma_fence_set_error + dma_fence_signal): state 1, so
// waiters wake with success and dependent work runs, and the error stays readable.
inline bool BdwFenceCompleteError(BdwFence* f,int32_t error,uint64_t signalNs=0){
    if(!f)return false;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&f->state,&expected,3,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return false;
    f->error=error;
    f->signalNs=signalNs?signalNs:BdwFenceClockNs();
    __atomic_store_n(&f->state,1u,__ATOMIC_RELEASE);
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_HOST_TEST)
    ProfilerTraceFencePublished(f->traceId, 1u);
    BdwGpuFenceSignalled(f->traceId);
#else
    BdwGpuFenceSignalled();
#endif
    return true;
}
// The error a completed fence carries: its own, else (timeline point / chain node) the first
// error along its dependency chain. 0 while pending or for a clean completion.
inline int32_t BdwFenceError(const BdwFence* f){
    for(uint32_t hops=0;f&&hops<64;++hops,f=f->dependency){
        if(__atomic_load_n(&f->state,__ATOMIC_ACQUIRE)!=1)return 0;
        if(f->error)return f->error;
    }
    return 0;
}
// Prepare a timeline node after an unpublished predecessor from the same
// admission transaction. The caller serializes all sync-object publication.
inline BdwFence* BdwFencePrepareTimelineAfter(BdwFence* predecessor,uint64_t point,BdwFence* dependency=nullptr){
    if(dependency)for(auto* ancestor=predecessor;ancestor;ancestor=ancestor->predecessor)
        if(ancestor==dependency){dependency=nullptr;break;}
    const uint64_t sequence=predecessor && predecessor->isTimeline && predecessor->point>point?predecessor->point:point;
    auto* result=BdwFenceCreate(false,predecessor,sequence,dependency);
    if(result){result->isTimeline=1;result->orderedPredecessor=predecessor && predecessor->isTimeline && point>predecessor->point;}
    return result;
}
// Owner must keep this object alive and initialize it before publication.
// Replacing/clearing is serialized with acquiring a reference to the current
// fence. A null fence means no submission, not a completed submission.
class BdwBinarySync {
    KMutex mutex_{};BdwFence* current_=nullptr;bool initialized_=false;
public:
    BdwBinarySync()=default;
    BdwBinarySync(const BdwBinarySync&)=delete;
    BdwBinarySync& operator=(const BdwBinarySync&)=delete;
    bool Init(){if(initialized_)return false;KMutexInit(&mutex_);initialized_=true;return true;}
    bool Replace(BdwFence* next){
        if(!initialized_)return false;BdwFenceRef(next);KMutexLock(&mutex_);
        auto* old=current_;current_=next;KMutexUnlock(&mutex_);BdwFenceUnref(old);return true;
    }
    BdwFence* Acquire(){
        if(!initialized_)return nullptr;KMutexLock(&mutex_);auto* f=current_;BdwFenceRef(f);KMutexUnlock(&mutex_);return f;
    }
    void Close(){if(initialized_){Replace(nullptr);initialized_=false;}}
};

// Internal timeline point registry. Preparation does not publish a fence;
// callers must serialize queue admission and handle a failed Publish before
// exposing work. Point zero retains its separate binary-sync meaning.
class BdwTimelineSync {
    KMutex mutex_{};BdwFence* head_=nullptr;bool initialized_=false;
public:
    BdwTimelineSync()=default;
    BdwTimelineSync(const BdwTimelineSync&)=delete;
    BdwTimelineSync& operator=(const BdwTimelineSync&)=delete;
    bool Init(){if(initialized_)return false;KMutexInit(&mutex_);initialized_=true;return true;}
    BdwFence* Prepare(uint64_t point,BdwFence* dependency=nullptr){
        if(!initialized_)return nullptr;
        KMutexLock(&mutex_);BdwFence* result=nullptr;BdwFence* retired=nullptr;
        // Completed successful history can be represented by one anchor;
        // outstanding readers still retain their original immutable chain.
        uint64_t historyNs=0;
        if(head_ && head_->predecessor && BdwFenceState(head_,&historyNs)==1){
            auto* anchor=BdwFenceCreate(true,nullptr,head_->point,nullptr,historyNs);
            if(anchor){anchor->isTimeline=head_->isTimeline;retired=head_;head_=anchor;}
        }
        // Like dma_fence_chain, an out-of-order insertion starts a new
        // ordering context and keeps the sequence number from decreasing.
        result=BdwFencePrepareTimelineAfter(head_,point,dependency);
        KMutexUnlock(&mutex_);BdwFenceUnref(retired);return result;
    }
    bool Publish(BdwFence* fence){
        if(!initialized_ || !fence || !fence->isTimeline)return false;
        KMutexLock(&mutex_);
        const bool accepted=fence->predecessor==head_;
        BdwFence* old=nullptr;if(accepted){BdwFenceRef(fence);old=head_;head_=fence;}
        KMutexUnlock(&mutex_);BdwFenceUnref(old);return accepted;
    }
    bool Replace(BdwFence* fence){
        if(!initialized_)return false;BdwFenceRef(fence);KMutexLock(&mutex_);
        auto* old=head_;head_=fence;KMutexUnlock(&mutex_);BdwFenceUnref(old);return true;
    }
    BdwFence* Find(uint64_t point){
        if(!initialized_)return nullptr;
        KMutexLock(&mutex_);auto* found=head_;
        if(!point){BdwFenceRef(found);}
        else if(found && found->isTimeline && found->point>=point){
            while(found->orderedPredecessor && found->predecessor->point>=point)found=found->predecessor;
            BdwFenceRef(found);
        }else found=nullptr;
        KMutexUnlock(&mutex_);return found;
    }
    uint64_t Query(bool lastSubmitted){
        if(!initialized_)return 0;KMutexLock(&mutex_);auto* current=head_;
        uint64_t point=lastSubmitted && current && current->isTimeline?current->point:0;
        if(!lastSubmitted)for(;current && current->isTimeline;current=current->orderedPredecessor?current->predecessor:nullptr)
            if(BdwFenceState(current)){point=current->point;break;}
        KMutexUnlock(&mutex_);return point;
    }
    void Close(){if(!initialized_)return;KMutexLock(&mutex_);auto* old=head_;head_=nullptr;
        KMutexUnlock(&mutex_);BdwFenceUnref(old);initialized_=false;}
};
}
