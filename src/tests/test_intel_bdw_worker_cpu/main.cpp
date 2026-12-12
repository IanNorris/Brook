// gpu-submit CPU (12 Dec): the render allocator's page pool and the
// periodic worker summary window.
#include <cstdio>
#include <vector>
#include "../../kernel/src/intel_bdw_page_pool.h"
#include "../../kernel/src/intel_bdw_worker_summary.h"
using namespace brook;
static unsigned failures;
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);++failures;}}while(0)
static uint8_t backing[8][4096];
static BdwOwnedPage Page(unsigned i){return {0x100000ull+uint64_t(i)*4096,backing[i]};}

static void Pool(){
    BdwPagePool<4> pool;BdwOwnedPage p{};
    CHECK(!pool.Take(p) && pool.Stats().misses==1);              // empty: caller uses the PMM
    CHECK(!pool.Give({}) && !pool.Give({0x1001,backing[0]}) && !pool.Give({0x2000,nullptr}));
    CHECK(pool.Count()==0 && pool.Stats().overflow==3);           // malformed pages go back to the PMM
    for(unsigned i=0;i<4;++i)CHECK(pool.Give(Page(i)));
    CHECK(!pool.Give(Page(4)) && pool.Count()==4);                // full: bounded memory
    CHECK(pool.Take(p) && p.dma==Page(3).dma && p.cpu==Page(3).cpu); // LIFO: most recently used first
    CHECK(pool.Count()==3 && pool.Stats().hits==1 && pool.Stats().returned==4);
    // Pages handed out are always distinct while they are out.
    std::vector<uint64_t> out;
    while(pool.Take(p))out.push_back(p.dma);
    CHECK(out.size()==3);
    for(size_t i=0;i<out.size();++i)for(size_t j=0;j<i;++j)CHECK(out[i]!=out[j]);
    // A job's worth of frees followed by the same allocations never misses.
    for(unsigned i=0;i<4;++i)CHECK(pool.Give(Page(i)));
    const auto before=pool.Stats();
    for(unsigned i=0;i<4;++i)CHECK(pool.Take(p));
    CHECK(pool.Stats().hits==before.hits+4 && pool.Stats().misses==before.misses);
    // Drain releases every pooled page exactly once.
    for(unsigned i=0;i<3;++i)CHECK(pool.Give(Page(i)));
    unsigned released=0;uint64_t sum=0;pool.Drain([&](const BdwOwnedPage& page){++released;sum+=page.dma;});
    CHECK(released==3 && sum==Page(0).dma+Page(1).dma+Page(2).dma && pool.Count()==0 && !pool.Take(p));
}

static void Summary(){
    BdwWorkerSummary s;BdwWorkerSummarySample t{},d{};uint64_t elapsed=0;
    CHECK(!s.Due(1000,t,60000,d,elapsed));                          // opens the window
    t.jobs=10;t.pages=50000;t.flushedPages=0;t.prepareUs=4000;t.poolHits=400;t.poolMisses=2;
    CHECK(!s.Due(30000,t,60000,d,elapsed));                         // not yet due
    CHECK(s.Due(61000,t,60000,d,elapsed));
    CHECK(elapsed==60000 && d.jobs==10 && d.pages==50000 && d.prepareUs==4000 && d.poolHits==400 && d.poolMisses==2);
    CHECK(BdwWorkerSummaryPerJob(d.pages,d.jobs)==5000 && BdwWorkerSummaryPerJob(5,0)==0);
    CHECK(!s.Due(125000,t,60000,d,elapsed));                        // no jobs in the window: silent
    t.jobs+=3;t.flushedPages+=900;
    CHECK(!s.Due(130000,t,60000,d,elapsed));                        // window reopened at 125000
    CHECK(s.Due(185000,t,60000,d,elapsed) && d.jobs==3 && d.flushedPages==900 && d.pages==0 && elapsed==60000);
    BdwWorkerSummarySample reset{};reset.jobs=1;                     // counters went backwards: reopen
    CHECK(!s.Due(250000,reset,60000,d,elapsed));
    reset.jobs=2;CHECK(s.Due(310000,reset,60000,d,elapsed) && d.jobs==1);
    CHECK(!s.Due(5,reset,60000,d,elapsed));                         // clock went backwards: reopen
}

int main(){
    Pool();Summary();
    if(failures){std::fprintf(stderr,"%u failures\n",failures);return 1;}
    std::puts("test_intel_bdw_worker_cpu: ok");return 0;
}
