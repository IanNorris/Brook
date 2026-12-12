#include "display_power.h"
#include "platform/hardware_ids.h"
#include "intel_bdw_scanout_target.h"
#include "pci.h"
#include "memory/virtual_memory.h"
#include "memory/physical_memory.h"
#include "boot_protocol/boot_protocol.h"
#include "apic.h"
#include "input.h"
#include "spinlock.h"
#include "serial.h"
#include "vfs.h"
#include "window.h"

namespace brook {
namespace {
DisplayBacklightController controller;
auto& backlight=controller.pwm;
auto& policy=controller.idle;
SpinLock lock;
volatile uint32_t* cpuPage=nullptr;
volatile uint32_t* pchPage=nullptr;
bool inhibited=false,inhibitChecked=false;
uint64_t inhibitCheckedMs=0;
uint32_t Read(void*,uint32_t offset) {
    auto* page=offset<0xc0000?cpuPage:pchPage;
    return page[(offset&4095)/4];
}
void Write(void*,uint32_t offset,uint32_t value) {
    auto* page=offset<0xc0000?cpuPage:pchPage;
    page[(offset&4095)/4]=value;
}
BacklightIo io{nullptr,Read,Write};

// Only local input counts as activity (display_idle.h).
uint64_t ActivitySequence() { return InputLatestLocalSequence(); }

bool DeviceRange(const BootProtocol* boot,uint64_t base) {
    if(!base || (base&4095) || base>~uint64_t{0}-4096)return false;
    for(uint32_t i=0;i<boot->memoryMapCount;++i){
        const auto& d=boot->memoryMap[i];
        if(d.pageCount>(~uint64_t{0}-d.physicalStart)/4096)return false;
        const uint64_t end=d.physicalStart+d.pageCount*4096;
        if(d.physicalStart>=base+4096 || end<=base)continue;
        if(d.type!=MemoryType::Mmio && d.type!=MemoryType::Reserved)return false;
    }
    return true;
}
volatile uint32_t* Map(uint64_t physical) {
    const auto address=VmmAllocPages(1,VMM_WRITABLE|VMM_NO_EXEC,MemTag::Device,KernelPid);
    if(!address)return nullptr;
    const auto leaf=VmmDetachPage(KernelPageTable,address);
    if(leaf)PmmFreePage(VmmLeafPhysical(leaf));
    if(!VmmMapPage(KernelPageTable,address,PhysicalAddress(physical),
        VMM_WRITABLE|VMM_NO_EXEC|VMM_CACHE_DISABLE|VMM_WRITE_THRU,MemTag::Device,KernelPid)){
        VmmFreePages(address,1);return nullptr;
    }
    // Boot-lifetime borrowed MMIO mapping, deliberately never VmmFreePages'd.
    return reinterpret_cast<volatile uint32_t*>(address.raw());
}
}
void DisplayPowerConfigure(const BootProtocol* boot) {
    if(!boot || cpuPage || pchPage)return;
    bool lpt=false;PciBootEntry gpu{};bool found=false;
    for(uint32_t i=0;i<PciBootInventoryCount();++i){
        PciBootEntry e{};PciBootInventoryRead(i,&e);const auto& d=e.device;
        if(platform::LynxPointLpLpcIds(d.vendorId,d.deviceId) && d.classCode==6 && d.subclass==1)lpt=true;
        if(platform::BdwGt2DellBoardIds(d.vendorId,d.deviceId,e.subsystemVendor,e.subsystemDevice) &&
           d.classCode==3 && !(e.headerType&0x7f)){
            gpu=e;found=true;
        }
    }
    if(!found || !lpt)return;
    const auto& d=gpu.device;
    if(!(gpu.command&2) || PciBarIsIo(d.bar[0]) || !PciBarIs64(d.bar[0])){
        backlight.reason="GPU MMIO decode/layout unavailable";return;
    }
    const uint64_t base=PciBarMemBase32(d.bar[0])|(uint64_t(d.bar[1])<<32);
    if(!base || base>~uint64_t{0}-0xc9000 || !DeviceRange(boot,base+0x48000) || !DeviceRange(boot,base+0xc8000)){
        backlight.reason="GPU register range overlaps RAM or is invalid";return;
    }
    cpuPage=Map(base+0x48000);pchPage=Map(base+0xc8000);
    if(!cpuPage || !pchPage){backlight.reason="Backlight register mapping failed";return;}
    backlight.Probe(io);
    policy.Reset(ApicTickCount(),ActivitySequence());
    // Display idle is on by default wherever the backlight backend qualifies
    // (Ian, 12 Dec, answer 4), except Recovery and headless boots.
    if(backlight.ready && BootHasTiming(boot) && !(boot->timing.flags & BootTimingRecovery) &&
       !BootIsHeadless(boot)) policy.timeoutSeconds=BROOK_DISPLAY_IDLE_DEFAULT;
    // The existing explicit boot marker still overrides the platform default.
    if(backlight.ready)if(auto* file=VfsOpen("/etc/display-idle-seconds",VFS_O_STREAM)){
        char data[8]{};uint64_t offset=0;VnodeStat st{};uint32_t seconds=0;
        const bool valid=!VfsStat(file,&st) && !st.isDir && st.size && st.size<=6 &&
            VfsRead(file,data,st.size,&offset)==int(st.size) && DisplayIdleSecondsParse(data,st.size,seconds);
        VfsRelease(file);if(valid)policy.timeoutSeconds=seconds;
        else {
            policy.timeoutSeconds=0;
            SerialPuts("backlight: invalid display-idle-seconds; idle disabled\n");
        }
    }
    SerialPrintf("backlight: %s available=%u idle_seconds=%u\n",backlight.reason,backlight.ready?1u:0u,policy.timeoutSeconds);
}
DisplayPowerStatus DisplayPowerRead() {
    SpinLockAcquire(&lock);
    DisplayPowerStatus out{bool(cpuPage&&pchPage),backlight.ready,backlight.on,backlight.uncertain,inhibited,inhibitCheckedMs,
        policy.timeoutSeconds,policy.lastActivityMs,policy.restoreAtMs,backlight.reason,backlight.original,{}};
    if(out.mapped)out.current=backlight.Read(io);
    SpinLockRelease(&lock);return out;
}
bool DisplayPowerSetOn(bool on,uint32_t restoreSeconds) {
    SpinLockAcquire(&lock);
    const bool result=controller.SetOn(io,on,restoreSeconds,ApicTickCount(),ActivitySequence());
    SpinLockRelease(&lock);return result;
}
bool DisplayPowerSetIdle(uint32_t seconds) {
    SpinLockAcquire(&lock);
    const bool result=controller.SetIdle(io,seconds,ApicTickCount(),ActivitySequence());
    SpinLockRelease(&lock);return result;
}
int32_t DisplayPowerGetIdle() {
    SpinLockAcquire(&lock);
    const int32_t seconds=backlight.ready?static_cast<int32_t>(policy.timeoutSeconds):-1;
    SpinLockRelease(&lock);
    return seconds;
}
void DisplayPowerTick(uint64_t now,uint64_t inputSequence) {
    if(!backlight.ready)return;
    // Only the compositor thread ticks. The WM mutex is taken here, outside
    // the display-power spinlock, and at most once a second.
    const bool poll=!inhibitChecked || now<inhibitCheckedMs || now-inhibitCheckedMs>=1000;
    const bool active=poll?WmIdleInhibitActive():inhibited;
    SpinLockAcquire(&lock);
    if(poll){
        if(active!=inhibited)
            SerialPrintf("backlight: idle inhibit %s\n",active?"active":"released");
        inhibited=active;inhibitChecked=true;inhibitCheckedMs=now;
    }
    controller.Tick(io,now,inputSequence,inhibited);
    SpinLockRelease(&lock);
}
// Every panic and exception path calls this before drawing: first re-arm the
// firmware GOP surface if a flip path moved plane A (MMIO only, lock-free,
// bounded wait for the latch), then restore a dimmed backlight.
void DisplayPowerPanicRestore(){BdwScanoutPanicRestore();backlight.PanicRestore(io);}
}
