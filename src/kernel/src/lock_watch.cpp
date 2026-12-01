#include "lock_watch.h"
#include "apic.h"
#include "kprintf.h"
#include "process.h"
#include "smp.h"
#include "tsc_clock.h"

namespace brook {
bool g_lockWatchEnabled;
namespace {
constexpr unsigned Slots = 1024;
constexpr unsigned Probes = 8;
constexpr unsigned Frames = 6;
constexpr uint64_t ThresholdNs = 100000000;
enum Phase : uint64_t { Free, Filling, Held, Finished };
struct Record {
    uint64_t version; // monotonically increasing; low bits are the phase
    uint64_t reported; // last version logged as an active hold
    uint64_t lock, start, elapsed;
    uint32_t tid, cpu;
    uint8_t kind;
    uint64_t stack[Frames];
};
Record records[Slots];
uint64_t dropped;

uint64_t Now()
{
    return TscClockAvailable() ? TscClockReadNs() : ApicTickCount() * 1000000ull;
}

unsigned Entry(const void* lock,unsigned offset)
{
    const auto key=reinterpret_cast<uint64_t>(lock);
    return unsigned((key ^ (key >> 11)) >> 2) + offset;
}
}

void LockWatchEnable()
{
    __atomic_store_n(&g_lockWatchEnabled, true, __ATOMIC_RELEASE);
}

void LockWatchAcquireRecord(const void* lock, LockWatchKind kind)
{
    for (unsigned probe=0; probe<Probes; ++probe) {
        auto& e=records[Entry(lock,probe) % Slots];
        uint64_t version=__atomic_load_n(&e.version,__ATOMIC_RELAXED);
        if ((version & 3) != Free ||
            !__atomic_compare_exchange_n(&e.version,&version,version+Filling,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            continue;
        uint32_t cpu;
        const Process* proc;
        __asm__ volatile("movl %%gs:176,%0; movq %%gs:184,%1" : "=r"(cpu),"=r"(proc));
        __atomic_store_n(&e.lock,reinterpret_cast<uint64_t>(lock),__ATOMIC_RELAXED);
        __atomic_store_n(&e.start,Now(),__ATOMIC_RELAXED);
        __atomic_store_n(&e.tid,proc ? uint32_t(proc->pid) : 0,__ATOMIC_RELAXED);
        __atomic_store_n(&e.cpu,cpu,__ATOMIC_RELAXED);
        __atomic_store_n(&e.kind,uint8_t(kind),__ATOMIC_RELAXED);
        auto frame=reinterpret_cast<uint64_t>(__builtin_frame_address(0));
        for(unsigned i=0;i<Frames;++i){
            uint64_t pc=0;
            // Never dereference another task's stack. IRQ/boot stacks that
            // are outside the running task's stack simply have no callers.
            if(proc&&frame&&!(frame&7)&&frame>=proc->kernelStackBase&&
               frame<proc->kernelStackTop&&proc->kernelStackTop-frame>=16){
                const auto* words=reinterpret_cast<const uint64_t*>(frame);
                pc=words[1];
                frame=words[0]>frame?words[0]:0;
            }else frame=0;
            __atomic_store_n(&e.stack[i],pc,__ATOMIC_RELAXED);
        }
        __atomic_store_n(&e.version,version+Held,__ATOMIC_RELEASE);
        return;
    }
    __atomic_add_fetch(&dropped,1ull,__ATOMIC_RELAXED);
}

void LockWatchReleaseRecord(const void* lock)
{
    for(unsigned probe=0;probe<Probes;++probe){
        auto& e=records[Entry(lock,probe) % Slots];
        const uint64_t version=__atomic_load_n(&e.version,__ATOMIC_ACQUIRE);
        if((version&3)!=Held||
           __atomic_load_n(&e.lock,__ATOMIC_RELAXED)!=reinterpret_cast<uint64_t>(lock)) continue;
        const uint64_t start=__atomic_load_n(&e.start,__ATOMIC_RELAXED);
        const uint64_t now=Now();
        if(now>=start&&now-start>=ThresholdNs&&__atomic_load_n(&e.reported,__ATOMIC_RELAXED)!=version){
            __atomic_store_n(&e.elapsed,now-start,__ATOMIC_RELAXED);
            __atomic_store_n(&e.version,version-Held+Finished,__ATOMIC_RELEASE);
        }else __atomic_store_n(&e.version,version-Held+4,__ATOMIC_RELEASE);
        return;
    }
}

void LockWatchReport()
{
    if(!__atomic_load_n(&g_lockWatchEnabled,__ATOMIC_ACQUIRE))return;
    const uint64_t now=Now();
    static uint32_t cursor;
    static uint64_t lastDropReport;
    if(now-lastDropReport>=5000000000ull){
        const uint64_t lost=__atomic_exchange_n(&dropped,0ull,__ATOMIC_RELAXED);
        if(lost)KPrintf("lock-watch: dropped %lu acquisitions (table busy)\n",lost);
        lastDropReport=now;
    }
    for(unsigned scan=0,reports=0;scan<Slots&&reports<8;++scan){
        auto& e=records[cursor++%Slots];
        const uint64_t version=__atomic_load_n(&e.version,__ATOMIC_ACQUIRE);
        const uint64_t phase=version&3;
        if(phase!=Held&&phase!=Finished)continue;
        if(phase==Finished&&__atomic_load_n(&e.reported,__ATOMIC_RELAXED)==version-1){
            __atomic_store_n(&e.version,version-Finished+4,__ATOMIC_RELEASE);
            continue;
        }
        const uint64_t start=__atomic_load_n(&e.start,__ATOMIC_RELAXED);
        if(phase==Held&&(__atomic_load_n(&e.reported,__ATOMIC_RELAXED)==version||
                         now<start||now-start<ThresholdNs)) continue;
        const uint64_t elapsed=phase==Held?now-start:__atomic_load_n(&e.elapsed,__ATOMIC_RELAXED);
        const uint64_t lock=__atomic_load_n(&e.lock,__ATOMIC_RELAXED);
        const uint32_t tid=__atomic_load_n(&e.tid,__ATOMIC_RELAXED),cpu=__atomic_load_n(&e.cpu,__ATOMIC_RELAXED);
        const unsigned kind=__atomic_load_n(&e.kind,__ATOMIC_RELAXED);
        uint64_t stack[Frames];
        for(unsigned i=0;i<Frames;++i)stack[i]=__atomic_load_n(&e.stack[i],__ATOMIC_RELAXED);
        if(__atomic_load_n(&e.version,__ATOMIC_ACQUIRE)!=version)continue;
        if(phase==Held) __atomic_store_n(&e.reported,version,__ATOMIC_RELAXED);
        else __atomic_store_n(&e.version,version-Finished+4,__ATOMIC_RELEASE);
        ++reports;
        KPrintf("lock-watch: %s kind=%u lock=%lx tid=%u cpu=%u hold_ms=%lu\n",
                phase==Held?"held":"released",kind,lock,tid,cpu,elapsed/1000000);
        KPrintf("lock-watch: acquire stack %lx %lx %lx %lx %lx %lx\n",
                stack[0],stack[1],stack[2],stack[3],stack[4],stack[5]);
    }
}
} // namespace brook
