// User-fault diagnostics: output routing (deferred tail vs polled panic UART)
// and the rate limiter behind FAULT_SIG and the fatal summary.
#include <cstdint>
#include <cstdio>
#include <string>
#include "../../shared/inc_km/fault_output.h"
#include "../../shared/inc_km/panic_serial.h"
#include "../../kernel/src/fault_dump_policy.h"
using namespace brook;
namespace {int failures=0;}
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"fault output line %d: %s\n",__LINE__,#x);++failures;}}while(0)

// The kernel port (serial.cpp SerialFaultPutChar) with the UART modelled: the
// tail is memory, the polled path waits for THR-empty once per byte.
struct Port {
    bool panic=false;
    std::string ring,uart;
    uint64_t uartPolls=0;
    PanicSerialState state;
    bool panicInProgress(){return panic;}
    void tail(char c){ring.push_back(c);}
    void polled(char c){
        struct Io {
            Port& p;
            bool ready(){++p.uartPolls;return true;}
            void write(uint8_t b){p.uart.push_back(static_cast<char>(b));}
            void pause(){}
        } io{*this};
        PanicSerialWrite(state,io,c,100000);
    }
};
static void Puts(Port& port,const char* s){while(*s)FaultOutputPutChar(port,*s++);}

static void Routing(){
    CHECK(FaultOutputSelect(false)==FaultOutputRoute::Tail);
    CHECK(FaultOutputSelect(true)==FaultOutputRoute::PanicPolled);

    // A user fault (no panic declared): a whole forensic dump touches the UART
    // zero times. This is the 200-480 ms IRQ-off hold on hardware.
    Port port;
    std::string dump;
    for(int i=0;i<40;++i)dump+="  R15 0x00007fffdeadbeef\n";
    Puts(port,"[FAULT] User fault vec=14\n");Puts(port,dump.c_str());
    CHECK(port.uartPolls==0 && port.uart.empty());
    CHECK(port.ring=="[FAULT] User fault vec=14\n"+dump);

    // A kernel panic: nothing more is queued behind a drain that will never
    // run; every byte goes out polled, with CRLF.
    port.panic=true;
    const auto queued=port.ring.size();
    CHECK(FaultOutputPutChar(port,'K')==FaultOutputRoute::PanicPolled);
    Puts(port,"=== KERNEL FAULT ===\n");
    CHECK(port.ring.size()==queued);
    CHECK(port.uart=="K=== KERNEL FAULT ===\r\n" && port.uartPolls==port.uart.size());

    // The route is chosen per byte, so a user dump overtaken by a panic on
    // another CPU stops queueing immediately.
    port.panic=false;
    CHECK(FaultOutputPutChar(port,'u')==FaultOutputRoute::Tail && port.ring.size()==queued+1);
}

static void RateLimit(){
    const uint32_t burst=FaultDumpLimits::SignalBurst;const uint64_t window=FaultDumpLimits::WindowMs;
    FaultRateWindow rate;
    // A handled-SIGSEGV storm: 1000 faults in one window log `burst` records.
    uint32_t admitted=0;
    for(uint64_t i=0;i<1000;++i){
        const auto d=rate.Admit(7,100+i%window,burst,window);
        admitted+=d.admitted;CHECK(!d.suppressedBefore);
    }
    CHECK(admitted==burst && rate.suppressed==1000-burst);
    // The next window's first record carries the count, once.
    auto d=rate.Admit(7,100+window,burst,window);
    CHECK(d.admitted && d.suppressedBefore==1000-burst);
    d=rate.Admit(7,101+window,burst,window);
    CHECK(d.admitted && !d.suppressedBefore);
    // Exactly at the window edge is a new window; just before it is not.
    FaultRateWindow edge;
    for(uint32_t i=0;i<burst+2;++i)edge.Admit(1,50,burst,window);
    CHECK(!edge.Admit(1,50+window-1,burst,window).admitted);
    d=edge.Admit(1,50+window,burst,window);
    CHECK(d.admitted && d.suppressedBefore==3);
    // A quiet window reports nothing.
    d=edge.Admit(1,50+3*window,burst,window);
    CHECK(d.admitted && !d.suppressedBefore);
    // A reused pid slot (new incarnation) starts clean and does not inherit
    // the previous owner's refusals, even inside the same window.
    for(uint32_t i=0;i<burst+5;++i)rate.Admit(7,5000,burst,window);
    CHECK(rate.suppressed==5);
    d=rate.Admit(8,5001,burst,window);
    CHECK(d.admitted && !d.suppressedBefore && rate.suppressed==0 && rate.count==1);
    // A crash loop of distinct processes against the machine-wide fatal budget
    // (one stream): 5 crashes per second for a minute are all recorded; 500
    // per second are capped at the burst.
    FaultRateWindow fatal;uint32_t slow=0,fast=0;
    for(uint64_t ms=0;ms<60000;ms+=200)slow+=fatal.Admit(1,ms,FaultDumpLimits::FatalBurst,window).admitted;
    CHECK(slow==300);
    uint64_t reported=0;
    for(uint64_t ms=100000;ms<110000;ms+=2){
        const auto f=fatal.Admit(1,ms,FaultDumpLimits::FatalBurst,window);
        fast+=f.admitted;reported+=f.suppressedBefore;
    }
    CHECK(fast==10*FaultDumpLimits::FatalBurst);
    CHECK(reported+fatal.suppressed==5000-fast);
    // The counter saturates instead of wrapping.
    FaultRateWindow full;full.Admit(1,0,1,window);full.suppressed=~uint32_t{0}-1;
    full.Admit(1,1,1,window);full.Admit(1,2,1,window);
    CHECK(full.suppressed==~uint32_t{0});
    // A zero burst admits nothing and keeps counting across windows.
    FaultRateWindow none;
    for(uint64_t i=0;i<5;++i)CHECK(!none.Admit(1,i*window,0,window).admitted);
    CHECK(none.suppressed==5);
}

int main(){
    Routing();RateLimit();
    if(failures)return 1;
    std::puts("fault output tests passed");
}
