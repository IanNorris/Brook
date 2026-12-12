#pragma once
#include <stdint.h>

namespace brook {
// Periodic gpu-submit summary for release kernels, whose diagnostic bridge
// commands are unavailable: one KLog line per window while jobs run, none
// while idle. Worker-thread only; fed cumulative totals after each job.
struct BdwWorkerSummarySample {
    uint64_t jobs,pages,flushedPages,prepareUs,poolHits,poolMisses;
    static constexpr unsigned Fields=6;
    uint64_t& at(unsigned i){uint64_t* f[Fields]={&jobs,&pages,&flushedPages,&prepareUs,&poolHits,&poolMisses};return *f[i];}
    uint64_t at(unsigned i)const{const uint64_t f[Fields]={jobs,pages,flushedPages,prepareUs,poolHits,poolMisses};return f[i];}
};
class BdwWorkerSummary {
    uint64_t windowStartMs_=0;
    BdwWorkerSummarySample base_{};
    bool started_=false;
public:
    // True when periodMs has elapsed since the window opened and at least
    // one job ran in it: delta then holds the window's counts and the next
    // window opens at nowMs. The first call only opens a window. Totals that
    // went backwards (a counter reset) reopen the window without a report.
    bool Due(uint64_t nowMs,const BdwWorkerSummarySample& totals,uint64_t periodMs,
             BdwWorkerSummarySample& delta,uint64_t& elapsedMs){
        if(!started_ || nowMs<windowStartMs_){started_=true;windowStartMs_=nowMs;base_=totals;return false;}
        constexpr unsigned fields=BdwWorkerSummarySample::Fields;
        for(unsigned i=0;i<fields;++i)if(totals.at(i)<base_.at(i)){windowStartMs_=nowMs;base_=totals;return false;}
        if(nowMs-windowStartMs_<periodMs)return false;
        if(totals.jobs==base_.jobs){windowStartMs_=nowMs;base_=totals;return false;}
        for(unsigned i=0;i<fields;++i)delta.at(i)=totals.at(i)-base_.at(i);
        elapsedMs=nowMs-windowStartMs_;windowStartMs_=nowMs;base_=totals;return true;
    }
};
inline uint64_t BdwWorkerSummaryPerJob(uint64_t total,uint64_t jobs){return jobs?total/jobs:0;}
}
