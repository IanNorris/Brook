#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>
#include "../../kernel/src/sched_lock_owner.h"
#include "../../kernel/src/irq_accounting.h"
using namespace brook;
static std::atomic<unsigned> failures{0};
// A ticket lock is strictly FIFO, so if the next ticket's thread is descheduled every
// other waiter spins until it runs again. With more runnable threads than CPUs (a loaded
// build host) a pure yield loop pays a scheduler time slice per handoff and the test took
// a minute instead of milliseconds. Waiters therefore yield briefly, then sleep, which
// hands the CPU to the thread that must make progress. The kernel has no such problem:
// its waiters are real CPUs, and the hypervisor yield hint covers a preempted holder.
constexpr unsigned SpinsBeforeSleep = 64;
// Acquisitions per thread. The counters start 50 below UINT32_MAX, so the ticket counter
// wraps exactly once, early in the run. Contention is forced by the first-ticket hold
// below, so the count only sets how long the run keeps hammering; a floor on the waiter
// counts guards that the contended path really ran.
// Phase one keeps the queue full (forced contention, 8 x 40 handoffs, which crosses the
// ticket wrap in its first 50). Phase two runs on one thread after all others have finished,
// so the queue is empty and every TicketTryClaim must succeed: spacing acquisitions out with
// sleeps does not do this under load, where sleeping threads wake together. Both phases are
// short because under heavy host load every contended handoff costs a scheduler wake-up.
constexpr unsigned CpuCount = 8, ContendedPerCpu = 40, UncontendedTryClaims = 30;
constexpr unsigned TotalAcquisitions = CpuCount * ContendedPerCpu + UncontendedTryClaims;
// Every thread but the first-ticket holder must wait at least once.
constexpr unsigned MinimumContendedWaits = CpuCount - 1;
constexpr auto WaitSleep = std::chrono::microseconds(50);
static void BackOff(unsigned& spins){
    if(++spins<SpinsBeforeSleep)std::this_thread::yield();else std::this_thread::sleep_for(WaitSleep);
}
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"owner line %d: %s\n",__LINE__,#x);++failures;}}while(0)
int main(){
    ReadyLockOwnerObservation owner;ReadyLockOwnerSnapshot snap{};
    CHECK(!owner.Enabled() && !owner.Owner());owner.Acquired(1,7);CHECK(!owner.Owner());
    owner.Mode(true);owner.Acquired(1,UINT32_MAX);
    CHECK(owner.Owner()==owner.Pack(1,UINT32_MAX));CHECK(!owner.Pack(64,1));
    unsigned calls=0;uint32_t serving=UINT32_MAX;
    auto hint=[&](unsigned cpu,uint8_t* out){++calls;CHECK(cpu==1);*out=1;return true;};
    owner.Waiting(2);owner.Observe(2,[&]{return serving;},hint);
    owner.Read(3,&snap);CHECK(snap.cpu[2].kind[unsigned(OwnerWaitObservation::Preempted)]==1 && calls==1);
    owner.Observe(2,[]{return 0u;},hint);CHECK(calls==1); // mismatched ticket never reads unrelated CPU hint
    owner.Observe(1,[&]{return serving;},hint);CHECK(calls==1); // self
    owner.Observe(2,[&]{return serving;},[&](unsigned,uint8_t*){++serving;return true;}); // handoff during hint
    owner.Observe(2,[]{return UINT32_MAX;},[](unsigned,uint8_t*){return false;});
    owner.Observe(2,[]{return UINT32_MAX;},[](unsigned,uint8_t* out){*out=2;return true;});
    owner.Mode(false);owner.Releasing(1,UINT32_MAX);CHECK(!owner.Owner()); // disable must not discard cleanup
    owner.Read(3,&snap);CHECK(snap.cpu[1].published==1 && snap.cpu[1].cleared==1 && !snap.cpu[1].errors);
    owner.Mode(true);owner.Observe(2,[]{return 0u;},hint);CHECK(calls==1); // publication gap is explicit, not guessed holder
    owner.Acquired(3,0);CHECK(owner.CpuIndex(owner.Owner())==3 && owner.Ticket(owner.Owner())==0);
    owner.Releasing(3,0);owner.Read(4,&snap);
    for(unsigned c=0;c<4;++c){uint64_t sum=0;for(auto count:snap.cpu[c].kind)sum+=count;CHECK(sum==snap.cpu[c].observations);}
    CHECK(snap.cpu[2].kind[unsigned(OwnerWaitObservation::Changed)]==1);
    CHECK(snap.cpu[2].kind[unsigned(OwnerWaitObservation::MissingSteal)]==1);
    CHECK(snap.cpu[2].otherHints==1 && snap.cpu[2].kind[unsigned(OwnerWaitObservation::NotPreempted)]==1);
    // A successor must publish after the predecessor cleared and advanced. An
    // old release after advance would erase the new owner and fails this check.
    owner.Acquired(1,9);owner.Releasing(1,9);owner.Acquired(2,10);
    CHECK(owner.Owner()==owner.Pack(2,10));owner.Releasing(2,10);
    owner.Acquired(64,0);CHECK(!owner.Owner());owner.Observe(64,[]{return 1u;},hint);
    const auto old=snap.cpu[0].observations;owner.Read(64,nullptr);CHECK(snap.cpu[0].observations==old);

    // Drive the exact wait-path decision with fake hypercalls, not lock entry.
    ReadyLockOwnerObservation hinted;CHECK(!hinted.YieldMode(true));hinted.Mode(true);CHECK(hinted.YieldMode(true));
    hinted.Acquired(1,10);unsigned yields=0,flagReads=0;bool spent=false;
    auto preempted=[](unsigned cpu,uint8_t* out){CHECK(cpu==1);*out=1;return true;};
    auto perform=[&](unsigned cpu,int64_t* returned){CHECK(cpu==1);++yields;*returned=0;return true;};
    auto flags=[&]{++flagReads;return uint64_t(0);};
    hinted.ObserveWait(2,10,spent,[]{return 10u;},preempted,perform,flags);
    CHECK(!spent && !yields); // ticket granted; no hint or hint-byte read needed
    hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,perform,[]{return uint64_t(0x200);});
    CHECK(!spent && !yields); // never hint with IF enabled
    hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,perform,flags);CHECK(spent && yields==1);
    for(unsigned i=0;i<20;++i)hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,perform,flags);
    CHECK(yields==1 && flagReads==2);hinted.Read(3,&snap);
    CHECK(snap.cpu[2].hintAttempted==1 && snap.cpu[2].hintBudgetExhausted==20 && snap.cpu[2].ifErrors==1);
    CHECK(snap.cpu[2].kind[unsigned(OwnerWaitObservation::AlreadyGranted)]==1);
    // Unsupported and nonzero returns each consume a single per-wait budget.
    spent=false;hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,[](unsigned,int64_t*){return false;},flags);CHECK(spent);
    spent=false;hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,[](unsigned,int64_t* result){*result=-1000;return true;},flags);CHECK(spent);
    // Ownership can change after qualification, before the final hint recheck.
    spent=false;unsigned reads=0;
    hinted.ObserveWait(2,11,spent,[&]{return ++reads<3?10u:11u;},preempted,perform,flags);CHECK(!spent && yields==1);
    // A callback changing IF is diagnosed; no code repairs/masks it silently.
    spent=false;unsigned ifReads=0;
    hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,perform,[&]{return ++ifReads==1?uint64_t(0):uint64_t(0x200);});
    CHECK(spent && yields==2);hinted.Read(3,&snap);
    CHECK(snap.cpu[2].hintUnsupported==1 && snap.cpu[2].hintErrors==1 && snap.cpu[2].hintRaces==1 && snap.cpu[2].ifErrors==2);
    hinted.Mode(false);CHECK(!hinted.YieldEnabled() && !hinted.Enabled());hinted.Releasing(1,10);
    hinted.Mode(true);CHECK(!hinted.YieldEnabled());hinted.Acquired(1,10);spent=false;
    hinted.ObserveWait(2,11,spent,[]{return 10u;},preempted,perform,flags);CHECK(!spent && yields==2);
    hinted.Releasing(1,10);

    // Actual atomic ticket admission, concurrent owners/readers, uint32 wrap,
    // normal and successful try claims. Publication never grants ownership.
    ReadyLockOwnerObservation concurrent;concurrent.Mode(true);
    volatile uint32_t next=UINT32_MAX-50,head=UINT32_MAX-50;
    std::atomic<unsigned> active{0};uint64_t protectedValue=0;
    std::vector<std::thread> threads;
    // Contention is forced, not hoped for. Every thread takes its first ticket, then all
    // wait at a barrier; whoever holds the first ticket keeps the lock until every other
    // thread has started waiting for it. A plain start barrier is not enough: on an
    // oversubscribed host the first thread to be scheduled finishes all its acquisitions
    // before the others run, and the contended path this test exists for never executes.
    std::atomic<unsigned> arrived{0},waitersReady{0},tryClaimSuccesses{0},othersFinished{0};
    const uint32_t firstTicketValue=next;
    uint32_t firstTickets[CpuCount];
    for(unsigned cpu=0;cpu<CpuCount;++cpu)threads.emplace_back([&,cpu]{
        firstTickets[cpu]=__atomic_fetch_add(&next,1,__ATOMIC_RELAXED);
        arrived.fetch_add(1);
        // Yield only (no sleep): a sleeping thread would wake after the others finished.
        while(arrived.load()<CpuCount)std::this_thread::yield();
        const unsigned acquisitions=ContendedPerCpu+(cpu==0?UncontendedTryClaims:0);
        for(unsigned i=0;i<acquisitions;++i){
            if(i==ContendedPerCpu){unsigned idleSpins=0;while(othersFinished.load()<CpuCount-1)BackOff(idleSpins);}
            uint32_t ticket=0;bool claimed=false;
            if(i==0)ticket=firstTickets[cpu];
            else if(i%3==0||i>=ContendedPerCpu){claimed=TicketTryClaim(&next,&head,[&](uint32_t t){unsigned spins=0;while(__atomic_load_n(&head,__ATOMIC_ACQUIRE)!=t)BackOff(spins);},TicketNoHook{},[&](uint32_t t){ticket=t;});
                if(claimed)tryClaimSuccesses.fetch_add(1);}
            if(!claimed){if(i!=0)ticket=__atomic_fetch_add(&next,1,__ATOMIC_RELAXED);bool waiting=false;unsigned spins=0;
                while(__atomic_load_n(&head,__ATOMIC_ACQUIRE)!=ticket){
                    if(!waiting){concurrent.Waiting(cpu);waiting=true;if(i==0)waitersReady.fetch_add(1);}
                    concurrent.Observe(cpu,[&]{return __atomic_load_n(&head,__ATOMIC_ACQUIRE);},[](unsigned,uint8_t* out){*out=1;return true;});
                    BackOff(spins);
                }
            }
            concurrent.Acquired(cpu,ticket);CHECK(active.fetch_add(1)==0);
            if(i==0&&ticket==firstTicketValue){unsigned holdSpins=0;while(waitersReady.load()<CpuCount-1)BackOff(holdSpins);}
            CHECK(concurrent.Owner()==concurrent.Pack(cpu,ticket));++protectedValue;
            CHECK(active.fetch_sub(1)==1);concurrent.Releasing(cpu,ticket);
            __atomic_fetch_add(&head,1,__ATOMIC_RELEASE);
        }
        if(cpu!=0)othersFinished.fetch_add(1);
    });
    for(auto& thread:threads)thread.join();concurrent.Mode(false);concurrent.Read(8,&snap);
    CHECK(protectedValue==TotalAcquisitions && !snap.owner && !snap.enabled && !snap.saturated && next==head);
    uint64_t published=0,cleared=0;
    for(unsigned c=0;c<CpuCount;++c){published+=snap.cpu[c].published;cleared+=snap.cpu[c].cleared;CHECK(!snap.cpu[c].errors && !snap.cpu[c].kind[unsigned(OwnerWaitObservation::Self)]);
        uint64_t sum=0;for(auto count:snap.cpu[c].kind)sum+=count;CHECK(sum==snap.cpu[c].observations);
    }
    CHECK(published==TotalAcquisitions && cleared==published);
    uint64_t waits=0,observations=0;
    for(unsigned c=0;c<CpuCount;++c){waits+=snap.cpu[c].waits;observations+=snap.cpu[c].observations;}
    std::printf("contention: waits=%llu observations=%llu\n",(unsigned long long)waits,(unsigned long long)observations);
    CHECK(waits>=MinimumContendedWaits && observations>=MinimumContendedWaits);
    std::printf("try-claim successes=%u\n",tryClaimSuccesses.load());
    CHECK(tryClaimSuccesses.load()>=UncontendedTryClaims); // the solo phase cannot fail a claim
    std::printf("READY_LOCK_OWNER %s\n",failures.load()?"FAIL":"PASS");return failures?1:0;
}
