#include <cassert>
#include "intel_backlight.h"
#include "idle_inhibit.h"
#include <cstring>
using namespace brook;
struct Device {
    BacklightRegisters registers{IntelBacklight::Enable|0x60000000,300,IntelBacklight::Enable,(1000u<<16)|200};
    uint32_t reads=0,writes=0,lastOffset=0,lastValue=0;
    bool corruptWrite=false;
    uint32_t& Reg(uint32_t offset){
        switch(offset){case IntelBacklight::CpuControl:return registers.cpuControl;
            case IntelBacklight::CpuDuty:return registers.cpuDuty;
            case IntelBacklight::PchControl:return registers.pchControl;
            case IntelBacklight::PchDuty:return registers.pchDuty;}
        assert(false);return registers.cpuControl;
    }
    BacklightIo io(){return {this,[](void* c,uint32_t offset){auto& d=*static_cast<Device*>(c);++d.reads;return d.Reg(offset);},
        [](void* c,uint32_t offset,uint32_t value){auto& d=*static_cast<Device*>(c);
            ++d.writes;d.lastOffset=offset;d.lastValue=value;d.Reg(offset)=value^(d.corruptWrite?1:0);}};}
};
int main(){
    uint32_t seconds=123;assert(DisplayIdleSecondsParse("300\n",4,seconds)&&seconds==300);
    assert(DisplayIdleSecondsParse("0",1,seconds)&&seconds==0);
    const char* invalidTimeouts[]={"","-1","86401","300\nmore","\n"};
    for(const auto* bad:invalidTimeouts)assert(!DisplayIdleSecondsParse(bad,__builtin_strlen(bad),seconds));
    assert(brook_display_idle_setting(123,"display_idle_seconds=0\r")==0);
    assert(brook_display_idle_setting(123,"display_idle_seconds=600")==BROOK_DISPLAY_IDLE_DEFAULT);
    assert(brook_display_idle_setting(123,"display_idle_seconds=86400")==BROOK_DISPLAY_IDLE_MAX);
    const char* invalidSettings[]={"display_idle_seconds=-1","display_idle_seconds=86401","display_idle_seconds=",
        "display_idle_seconds=000000","display_idle_seconds=5more","idle_seconds=42"};
    for(const auto* bad:invalidSettings)
        assert(brook_display_idle_setting(123,bad)==123);
    Device d;IntelBacklight b;
    assert(b.Probe(d.io()) && b.cpuRoute && !d.writes);b.PanicRestore(d.io());assert(!d.writes);
    const auto saved=d.registers;
    assert(b.SetOn(d.io(),false) && !b.on && d.writes==1 && d.lastOffset==IntelBacklight::CpuDuty && d.lastValue==0);
    assert(d.registers.pchDuty==saved.pchDuty && d.registers.pchControl==saved.pchControl && d.registers.cpuControl==saved.cpuControl);
    assert(b.SetOn(d.io(),false) && d.writes==1);
    assert(b.SetOn(d.io(),true) && b.on && d.registers.cpuDuty==saved.cpuDuty);
    assert(b.SetOn(d.io(),false));b.PanicRestore(d.io());assert(d.registers.cpuDuty==saved.cpuDuty);
    // Separate PCH override path, including active-low polarity, preserves all
    // firmware bits outside the duty field. Zero logical duty is off.
    d={};d.registers.cpuControl=0;d.registers.pchControl|=IntelBacklight::Override|(1u<<29);
    b={};assert(b.Probe(d.io()) && !b.cpuRoute && !d.writes);
    assert(b.SetOn(d.io(),false) && d.registers.pchDuty==(1000u<<16));
    assert(b.SetOn(d.io(),true) && d.registers.pchDuty==((1000u<<16)|200));
    // Reject unsupported/disabled/ambiguous/invalid firmware states without a
    // single PWM write; no speculative frequency or routing initialization.
    for(unsigned bad=0;bad<6;++bad){
        d={};if(bad==0)d.registers.pchControl=0;
        if(bad==1)d.registers.cpuControl=0;
        if(bad==2)d.registers.pchDuty=200;
        if(bad==3)d.registers.cpuDuty=0;
        if(bad==4)d.registers.cpuDuty=1001;
        if(bad==5)d.registers.cpuControl=0xffffffff;
        b={};assert(!b.Probe(d.io()) && !b.SetOn(d.io(),false));b.PanicRestore(d.io());assert(!d.writes);
    }
    // Firmware changes after admission invalidate writes, including emergency
    // restore when the saved route no longer describes current hardware.
    d={};b={};assert(b.Probe(d.io()));d.registers.pchControl^=IntelBacklight::Override;
    assert(!b.SetOn(d.io(),false) && !d.writes);b.PanicRestore(d.io());assert(!d.writes);
    d={};b={};assert(b.Probe(d.io()));d.registers.cpuDuty=250;
    assert(!b.SetOn(d.io(),false) && !b.SetOn(d.io(),true) && !d.writes);
    d={};b={};assert(b.Probe(d.io()));assert(b.SetOn(d.io(),false));d.registers.cpuDuty=1;
    assert(!b.SetOn(d.io(),false) && d.writes==1);
    d={};b={};assert(b.Probe(d.io()));d.corruptWrite=true;
    assert(!b.SetOn(d.io(),false) && b.uncertain);d.corruptWrite=false;
    assert(b.SetOn(d.io(),true) && !b.uncertain && d.registers.cpuDuty==300);
    // Panic may interrupt after a PWM write and before normal readback.
    assert(b.SetOn(d.io(),false));b.PanicRestore(d.io());assert(d.registers.cpuDuty==300);
    DisplayIdlePolicy p;assert(!p.Observe(100,8) && !p.Expired(100000));
    p.timeoutSeconds=5;assert(!p.Expired(5099) && p.Expired(5100));
    assert(p.Observe(5100,9) && !p.Expired(5100) && !p.Expired(10099));
    p.Reset(10000,9);p.restoreAtMs=13000;
    assert(!p.Observe(12999,9) && p.Observe(13000,9));
    p.Reset(13000,9);assert(!p.restoreAtMs);
    assert(!p.Observe(500,9) && !p.Expired(500)); // clock fallback/reversal resets idle
    p.timeoutSeconds=86400;p.Reset(0,0);assert(!p.Expired(86399999) && p.Expired(86400000));
    // Production controller used by the compositor: manual timed restoration,
    // genuine input wake, timeout reset/disable and invalid mutation rejection.
    DisplayBacklightController c;d={};assert(c.pwm.Probe(d.io()));
    assert(c.SetOn(d.io(),false,10,100,11) && !c.pwm.on);
    c.Tick(d.io(),101,11);assert(!c.pwm.on);
    c.Tick(d.io(),10100,11);assert(c.pwm.on && !c.idle.restoreAtMs);
    assert(c.SetOn(d.io(),false,0,11000,11));c.Tick(d.io(),11001,12);assert(c.pwm.on);
    assert(c.SetIdle(d.io(),5,12000,12));c.Tick(d.io(),16999,12);assert(c.pwm.on);
    c.Tick(d.io(),17000,12);assert(!c.pwm.on);c.Tick(d.io(),17001,13);assert(c.pwm.on);
    assert(c.SetIdle(d.io(),0,18000,13));c.Tick(d.io(),999999,13);assert(c.pwm.on);
    const auto count=d.writes;
    assert(!c.SetOn(d.io(),false,61,1000000,13));
    assert(!c.SetOn(d.io(),true,1,1000000,13));
    assert(!c.SetIdle(d.io(),86401,1000000,13) && d.writes==count);
    d.registers.cpuDuty=0;
    const auto activity=c.idle.lastActivityMs;
    assert(!c.SetOn(d.io(),true,0,1000000,14));
    assert(!c.SetIdle(d.io(),0,1000000,14) && c.idle.lastActivityMs==activity && d.writes==count);
    // Idle inhibitors (Firefox/Chromium video over zwp_idle_inhibit_manager_v1):
    // held activity, never a wake, full timeout after release, input still wakes.
    c={};d={};assert(c.pwm.Probe(d.io()) && c.SetIdle(d.io(),5,0,1));
    c.Tick(d.io(),4000,1,true);c.Tick(d.io(),60000,1,true);assert(c.pwm.on && c.idle.lastActivityMs==60000);
    c.Tick(d.io(),64999,1);assert(c.pwm.on);c.Tick(d.io(),65000,1);assert(!c.pwm.on);
    c.Tick(d.io(),70000,1,true);assert(!c.pwm.on); // an inhibitor does not wake a blanked panel
    c.Tick(d.io(),70001,2,true);assert(c.pwm.on);   // input does
    c.Tick(d.io(),200000,2,true);c.Tick(d.io(),204999,2);assert(c.pwm.on);
    // Hold never moves activity backwards across a clock reversal.
    p={};p.Reset(1000,0);p.Hold(500);assert(p.lastActivityMs==1000);p.Hold(2000);assert(p.lastActivityMs==2000);
    // Timed manual restore still fires while inhibited.
    assert(c.SetOn(d.io(),false,3,300000,2));c.Tick(d.io(),301000,2,true);assert(!c.pwm.on);
    c.Tick(d.io(),303000,2,true);assert(c.pwm.on);
    // Generic Dell's default deadline. Activity retains the software frame;
    // only PWM duty is written, at most once per idle/wake transition.
    c={};d={};assert(c.pwm.Probe(d.io()) && c.SetIdle(d.io(),BROOK_DISPLAY_IDLE_DEFAULT,100,1));
    c.Tick(d.io(),600099,1);assert(c.pwm.on && d.writes==0);
    c.Tick(d.io(),600100,1);assert(!c.pwm.on && d.writes==1);
    c.Tick(d.io(),600101,2);assert(c.pwm.on && d.writes==2 && d.registers.cpuDuty==300);
    const auto reads=d.reads;
    c.Tick(d.io(),600102,3);c.Tick(d.io(),600103,4);assert(d.writes==2 && d.reads==reads);
    c.Tick(d.io(),1200102,4);assert(c.pwm.on);
    c.Tick(d.io(),1200103,4);assert(!c.pwm.on && d.writes==3);
    c={};d={};assert(c.pwm.Probe(d.io()) && c.SetIdle(d.io(),1,0,1));
    d.registers.pchControl ^= IntelBacklight::Override;
    c.Tick(d.io(),1000,1);assert(c.pwm.on && !c.idle.timeoutSeconds && !d.writes);
    const auto refusedReads=d.reads;
    c.Tick(d.io(),1001,1);assert(d.reads==refusedReads);
    // Visibility: only live, shown, unminimised windows apply; hidden ones are reported.
    struct W{void* proc;uint16_t idleInhibitors,wmId,clientPid;bool visible,minimized;char appId[128],title[64];};
    int owner=0;W ws[5]{};
    ws[0]={&owner,2,1,40,true,false,"firefox","Netflix"};
    ws[1]={&owner,1,2,41,true,true,"chromium","YouTube"};    // minimised
    ws[2]={nullptr,3,3,0,true,false,"stale",""};               // destroyed slot
    ws[3]={&owner,0,4,42,true,false,"idle",""};
    ws[4]={&owner,1,5,43,false,false,"hidden",""};
    assert(IdleInhibitAny(ws,5));
    IdleInhibitSnapshot snap;IdleInhibitCollect(ws,5,snap);
    assert(snap.activeWindows==1 && snap.activeInhibitors==2 && snap.hiddenWindows==2 && snap.hiddenInhibitors==2 && snap.reported==3);
    assert(snap.clients[0].wmId==1 && snap.clients[0].pid==40 && snap.clients[0].visible && !std::strcmp(snap.clients[0].appId,"firefox"));
    assert(!snap.clients[1].visible && snap.clients[1].wmId==2 && snap.clients[2].wmId==5);
    ws[0].minimized=true;assert(!IdleInhibitAny(ws,5));ws[0].minimized=false;ws[0].idleInhibitors=0;assert(!IdleInhibitAny(ws,5));
    // Long text is truncated and terminated; the report is bounded.
    W many[IdleInhibitReportLimit+2]{};
    for(auto& w:many){w.proc=&owner;w.idleInhibitors=1;w.visible=true;std::memset(w.appId,'a',127);}
    IdleInhibitCollect(many,IdleInhibitReportLimit+2,snap);
    assert(snap.activeWindows==IdleInhibitReportLimit+2 && snap.reported==IdleInhibitReportLimit);
    assert(std::strlen(snap.clients[0].appId)==IdleInhibitTextSize-1);
}
