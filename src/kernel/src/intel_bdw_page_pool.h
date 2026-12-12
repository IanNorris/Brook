#pragma once
#include <stdint.h>
#include "intel_bdw_oneshot.h"

namespace brook {
// Bounded LIFO of private PMM pages kept by one Broadwell page allocator
// between submissions (12 Dec, Dell gpu-submit CPU).
//
// Every RCS job allocates its 37-page render image and its PPGTT table set
// and frees them again after the verified stop. Returning them to the PMM
// sends each page through the BRO-179 quarantine, so a steady stream of jobs
// keeps pmm_drain issuing all-CPU TLB barriers. These pages are kernel-private
// direct-map pages (KernelData, kernel pid, one reference, never user-mapped),
// so handing one straight back to the same owner needs no barrier. The pool
// stores nothing else and does not change page content: PmmAllocPage never
// zeroes, so every consumer already writes the whole page it uses.
//
// Not thread-safe: the owner serializes Take/Give (the kernel wraps it in a
// lock). Capacity bounds the memory held when submissions stop.
struct BdwPagePoolStats {uint64_t hits,misses,returned,overflow;};
template<unsigned Capacity> class BdwPagePool {
    static_assert(Capacity>0,"pool capacity");
    BdwOwnedPage pages_[Capacity]{};
    unsigned count_=0;
    BdwPagePoolStats stats_{};
public:
    // A pooled page, or false (the caller allocates from the PMM).
    bool Take(BdwOwnedPage& out){
        if(!count_){++stats_.misses;return false;}
        out=pages_[--count_];pages_[count_]={};++stats_.hits;return true;
    }
    // Keep a page for reuse; false when full or the page is malformed
    // (the caller then frees it to the PMM as before).
    bool Give(const BdwOwnedPage& page){
        if(!page.dma || !page.cpu || (page.dma&4095) || count_==Capacity){++stats_.overflow;return false;}
        pages_[count_++]=page;++stats_.returned;return true;
    }
    // Hand every pooled page to release (e.g. PmmFreePage) and empty the pool.
    template<class Release> void Drain(Release release){
        while(count_){const BdwOwnedPage p=pages_[--count_];pages_[count_]={};release(p);}
    }
    unsigned Count()const{return count_;}
    BdwPagePoolStats Stats()const{return stats_;}
};
}
