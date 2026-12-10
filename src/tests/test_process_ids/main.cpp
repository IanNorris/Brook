#include <cstdio>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <set>
#include <string>
#include "bridge_reply.h"
#include "bridge_task_stats.h"
#include "process_ids.h"
namespace {
int failures=0;
std::string reply;
void CollectReply(const char* bytes) { reply += bytes; }
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"PROCESS_IDS FAIL %d: %s\n",__LINE__,#x);++failures;}}while(0)
}
int main() {
    // Debug job limits count reservations through publication and are only
    // released with the PID, including failed construction and zombies.
    brook::ProcessIdPool<8> limited;
    brook::ProcessIdPool<8>::BudgetSnapshot snapshot{};
    CHECK(!limited.RegisterJob(0,2));CHECK(!limited.RegisterJob(257,2));
    CHECK(!limited.RegisterJob(1,8));CHECK(limited.RegisterJob(1,2));
    CHECK(limited.RegisterJob(1,2));CHECK(!limited.RegisterJob(1,3));
    CHECK(!limited.Allocate(true,2));CHECK(!limited.Allocate(false,1));
    auto one=limited.Allocate(true,1),two=limited.Allocate(true,1);
    CHECK(one&&two);CHECK(limited.Publish(one));CHECK(!limited.Allocate(true,1));
    CHECK(limited.JobSnapshot(1,snapshot));
    CHECK(snapshot.limit==2&&snapshot.reserved==2&&snapshot.peak==2&&snapshot.denied==1);
    CHECK(limited.RegisterJob(2,1));auto other=limited.Allocate(true,2);CHECK(other);
    auto untagged=limited.Allocate(true);CHECK(untagged);
    CHECK(limited.Release(two));CHECK(!limited.Release(two));
    CHECK(limited.JobSnapshot(1,snapshot)&&snapshot.reserved==1);
    CHECK(!limited.ForgetJob(1));
    auto replacement=limited.Allocate(true,1);CHECK(replacement);
    CHECK(limited.Release(one));CHECK(limited.Release(replacement));
    CHECK(limited.JobSnapshot(1,snapshot)&&snapshot.reserved==0&&snapshot.peak==2);
    CHECK(limited.ForgetJob(1));CHECK(!limited.JobSnapshot(1,snapshot));
    CHECK(limited.RegisterJob(1,3));CHECK(limited.JobSnapshot(1,snapshot));
    CHECK(snapshot.limit==3&&!snapshot.reserved&&!snapshot.peak&&!snapshot.denied);
    CHECK(limited.Release(other));CHECK(limited.Release(untagged));
    brook::ProcessIdPool<32> budgetRace;std::mutex budgetMutex;
    CHECK(budgetRace.RegisterJob(7,8));
    std::vector<uint16_t> held;std::vector<std::thread> budgetThreads;
    for(unsigned i=0;i<32;++i)budgetThreads.emplace_back([&]{
        std::lock_guard<std::mutex> lock(budgetMutex);
        auto id=budgetRace.Allocate(true,7);if(id)held.push_back(id);
    });
    for(auto& thread:budgetThreads)thread.join();
    CHECK(held.size()==8);
    brook::ProcessIdPool<32>::BudgetSnapshot raced{};
    CHECK(budgetRace.JobSnapshot(7,raced)&&raced.reserved==8&&raced.denied==24);
    for(auto id:held)CHECK(budgetRace.Release(id));
    CHECK(budgetRace.JobSnapshot(7,raced)&&!raced.reserved&&raced.peak==8);
    brook::ProcessIdPool<4> recycled;
    CHECK(recycled.RegisterJob(1,0));CHECK(recycled.RegisterJob(2,1));
    auto original=recycled.Allocate(true,1);CHECK(original==1);
    CHECK(recycled.Allocate(false)==2);CHECK(recycled.Allocate(false)==3);
    CHECK(!recycled.Allocate(true,1));
    brook::ProcessIdPool<4>::BudgetSnapshot first{},second{};
    CHECK(recycled.JobSnapshot(1,first)&&first.reserved==1&&first.denied==0);
    CHECK(recycled.Release(original));CHECK(recycled.Allocate(true,2)==original);
    CHECK(recycled.JobSnapshot(1,first)&&first.reserved==0);
    CHECK(recycled.JobSnapshot(2,second)&&second.reserved==1);
    CHECK(recycled.Release(original));CHECK(!recycled.Release(original));
    CHECK(recycled.Allocate(true)==original);CHECK(recycled.Release(original));
    CHECK(recycled.JobSnapshot(2,second)&&second.reserved==0&&second.peak==1);

    brook::ProcessIdPool<1024> pool;
    std::set<uint16_t> ids;
    for(unsigned i=1;i<1024;++i){auto id=pool.Allocate(true);CHECK(id==i);CHECK(ids.insert(id).second);}
    for(unsigned i=0;i<100;++i)CHECK(pool.Allocate(true)==0);
    CHECK(pool.Pending()==1023);CHECK(pool.SetUserClosed(true)==1023);
    CHECK(!pool.Release(0));CHECK(!pool.Release(1024));CHECK(!pool.Publish(0));
    for(auto id:ids)CHECK(pool.Publish(id));
    CHECK(pool.Pending()==0);CHECK(pool.UserClosed());
    CHECK(pool.Release(17));CHECK(!pool.Release(17));
    CHECK(pool.Allocate(true)==0);CHECK(pool.Allocate(false)==17);
    CHECK(pool.Publish(17));CHECK(!pool.Publish(17));CHECK(pool.Pending()==0);
    CHECK(pool.Release(17));CHECK(pool.SetUserClosed(false)==0);
    CHECK(pool.Allocate(true)==17);CHECK(pool.Pending()==1);
    CHECK(pool.Release(17));CHECK(pool.Pending()==0);CHECK(pool.Allocate(true)==17);
    CHECK(pool.Publish(17));CHECK(!pool.Publish(17));CHECK(pool.Pending()==0);

    // The production pool includes ID 4096 and still reserves ID zero.
    brook::ProcessIdPool<brook::TaskIdCapacity> production;
    for (uint16_t id = 1; id <= 4096; ++id) {
        CHECK(production.Allocate(true) == id);
        CHECK(production.Publish(id));
    }
    CHECK(production.Stats().capacity == 4096 && production.Stats().live == 4096);
    CHECK(!production.Allocate(true) && !production.Release(4097));
    CHECK(production.MarkTerminated(1024) && production.MarkTerminated(4096));
    CHECK(production.Stats().terminated == 2 && !production.Allocate(false));
    CHECK(production.Release(1024) && production.Release(4096));
    CHECK(production.Allocate(false) == 1024);
    CHECK(production.Allocate(false) == 4096);
    for (uint16_t id = 1; id <= 4096; ++id) CHECK(production.Release(id));
    CHECK(production.Stats().occupied == 0);

    // Occupied IDs outlive registration and can hit the limit while few
    // tasks are runnable. Kernel tasks count and idle contexts do not.
    brook::ProcessIdPool<4> pressure;
    auto pending=pressure.Allocate(true);
    auto kernel=pressure.Allocate(false);
    auto stillborn=pressure.Allocate(true);
    CHECK(pressure.Stats().unpublished==3 && pressure.Stats().pendingUser==2);
    CHECK(pressure.Publish(kernel) && pressure.Publish(stillborn,false));
    CHECK(pressure.Stats().live==1 && pressure.Stats().liveKernel==1 && pressure.Stats().terminated==1);
    CHECK(!pressure.Allocate(true) && pressure.Stats().exhausted==1);
    CHECK(pressure.Publish(pending));
    CHECK(pressure.Stats().peakLive==2 && pressure.Stats().peakOccupied==3);
    CHECK(pressure.MarkTerminated(kernel) && !pressure.MarkTerminated(kernel));
    CHECK(pressure.Stats().liveKernel==0 && pressure.Stats().terminated==2 && pressure.Stats().occupied==3);
    CHECK(pressure.Release(stillborn));
    CHECK(pressure.RegisterJob(1,1));
    auto heldJob=pressure.Allocate(true,1);
    CHECK(heldJob && !pressure.Allocate(true,1) && pressure.Stats().jobLimit==1);
    CHECK(!pressure.Allocate(true,9) && pressure.Stats().invalidJob==1);
    CHECK(pressure.SetUserClosed(true)==1);
    CHECK(!pressure.Allocate(true) && pressure.Stats().birthClosed==1 && pressure.Stats().exhausted==1);
    CHECK(pressure.Release(heldJob) && pressure.Release(kernel));
    const auto exact=pressure.Stats();
    CHECK(exact.occupied==exact.live+exact.unpublished+exact.terminated);
    CHECK(exact.live==1 && exact.terminated==0 && exact.unpublished==0);
    brook::BridgeReplyBuffer<CollectReply> formatter;
    // Start against a partially filled bridge reply to exercise chunking.
    const std::string prefix(700,'x');
    formatter.text(prefix.c_str());
    brook::WriteBridgeTaskStats(formatter,exact,{4,5,6},12,262144);
    formatter.send();
    CHECK(reply==prefix+
        R"({"capacity":3,"occupied":1,"peak_occupied":3,"unpublished":0,"live":1,"peak_live":2,"live_kernel":0,"live_user":1,"terminated_retained":0,"idle_contexts":12,"kernel_stack_bytes_per_task":262144,"allocation_refusals":{"pid_exhausted":1,"user_birth_closed":1,"job_limit":1,"invalid_job":1,"process_struct":4,"kernel_stack":5,"address_space":6}})");

    // Exercise the largest uint16_t pool and exhaustion without wrapping next.
    brook::ProcessIdPool<65536> large;
    for(unsigned i=1;i<65536;++i)CHECK(large.Allocate(false)==i);
    CHECK(large.Allocate(false)==0);CHECK(large.Release(65535));CHECK(large.Allocate(true)==65535);

    // A short-lived service ID must not become the next rendering worker's
    // TID while unused IDs remain. After wrap, the oldest free ID wins.
    brook::ProcessIdPool<8> rotating;
    CHECK(rotating.Allocate(true)==1);CHECK(rotating.Publish(1));CHECK(rotating.Release(1));
    CHECK(rotating.Allocate(true)==2);CHECK(rotating.Publish(2));CHECK(rotating.Release(2));
    for(unsigned i=3;i<8;++i)CHECK(rotating.Allocate(false)==i);
    CHECK(rotating.Allocate(true)==1);CHECK(rotating.Pending()==1);
    CHECK(rotating.Allocate(false)==2);CHECK(!rotating.Allocate(false));
    CHECK(rotating.Release(5));CHECK(rotating.Release(3));CHECK(rotating.Release(7));
    CHECK(rotating.SetUserClosed(true)==1);CHECK(!rotating.Allocate(true));
    CHECK(rotating.Allocate(false)==5);CHECK(rotating.Allocate(false)==3);CHECK(rotating.Allocate(false)==7);
    CHECK(rotating.Publish(1));CHECK(!rotating.Pending());CHECK(rotating.Release(1));
    CHECK(rotating.SetUserClosed(false)==0);CHECK(rotating.Allocate(true)==1);CHECK(rotating.Release(1));
    // FIFO indices wrap repeatedly, with occupied IDs skipped without losing
    // capacity or creating duplicates. This also exercises non-power-of-two capacity.
    brook::ProcessIdPool<7> wrapped;
    std::vector<uint16_t> queue;
    for(unsigned i=1;i<7;++i)queue.push_back(wrapped.Allocate(false));
    for(unsigned turn=0;turn<1000;++turn) {
        auto first=queue.front();queue.erase(queue.begin());CHECK(wrapped.Release(first));
        auto second=queue.front();queue.erase(queue.begin());CHECK(wrapped.Release(second));
        CHECK(wrapped.Allocate(false)==first);CHECK(wrapped.Allocate(false)==second);
        queue.push_back(first);queue.push_back(second);CHECK(!wrapped.Allocate(false));
    }

    // Owner-lock interleavings: a fence sees each construction reservation,
    // while already admitted births can still publish or unwind after closure.
    brook::ProcessIdPool<1024> concurrent;std::mutex mutex;
    std::atomic<unsigned> reserved{0};std::atomic<bool> closed{false};
    std::atomic<unsigned> races{0};std::vector<std::thread> threads;
    for(unsigned i=0;i<8;++i)threads.emplace_back([&,i]{
        uint16_t id;
        {std::lock_guard<std::mutex> lock(mutex);id=concurrent.Allocate(true);}
        if(!id){++races;return;}++reserved;
        while(!closed)std::this_thread::yield();
        {std::lock_guard<std::mutex> lock(mutex);
         if(concurrent.Allocate(true))++races;
         if(i&1){if(!concurrent.Publish(id))++races;}
         else if(!concurrent.Release(id))++races;}
    });
    while(reserved!=8)std::this_thread::yield();
    {std::lock_guard<std::mutex> lock(mutex);CHECK(concurrent.SetUserClosed(true)==8);}
    closed=true;for(auto& t:threads)t.join();
    CHECK(races==0);CHECK(concurrent.Pending()==0);CHECK(concurrent.UserClosed());
    CHECK(concurrent.SetUserClosed(false)==0);
    std::set<uint16_t> live;
    for(unsigned n=0;n<100000;++n) {
        auto id=concurrent.Allocate(true);CHECK(id!=0);
        CHECK(live.insert(id).second);CHECK(concurrent.Pending()==1);
        CHECK(concurrent.Publish(id));CHECK(concurrent.Pending()==0);
        live.erase(id);CHECK(concurrent.Release(id));
    }
    std::printf("PROCESS_IDS %s\n",failures?"FAIL":"PASS");return failures?1:0;
}
