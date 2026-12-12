#include <algorithm>
#include "debug_hardware.h"
#include "bridge_reply.h"
#include "shutdown.h"
#include "usb_boot_health.h"
#include "fs/compressed_vfs.h"
#include "vfs.h"
#include "pci.h"
#include "display_power.h"
#include "idle_inhibit.h"
#include "writable_desktop.h"
#include "usb_system.h"
#include "ahci_readonly.h"
#include "ahci_observe.h"
#include "acpi.h"
#include "dell_audio_probe.h"
#include "dell_i2c_probe.h"
#include "intel_vtd_observe.h"
#include "intel_bdw_gtt_probe.h"
#include "intel_bdw_scanout.h"
#include "intel_bdw_forcewake_adapter.h"
#include "hda_observe.h"
#include "native_tsc_observe.h"
#include "memory/virtual_memory.h"
#include "cpu.h"
#include "panic_snapshot.h"
#include <cassert>
#include <cstring>
#include <string>
std::string reply,dispatched;
unsigned powerCalls=0;std::string powerVerb,powerId;std::string activeId;
unsigned backlightCalls=0;uint32_t backlightSeconds=0;bool backlightOn=true;
bool audioProbePresent=false,hdaPciPresent=false;
bool pchPresent=false;
unsigned pchPortReads=0;
unsigned pchSmiReads=0;
bool CpuObserveMemoryTypes(uint64_t,uint64_t,brook::CpuMemoryTypeObservation& out){out={};out.patSlot0=6;out.page0.type=0;out.page1.type=0;return true;}
namespace brook {
uint16_t PchWatchdogTestRead16(uint16_t port){++pchPortReads;return port;}
uint32_t PchWatchdogTestRead32(uint16_t port){++pchSmiReads;assert(port==0x1830);return 0x2001;}
const AcpiPmTimerInfo& AcpiGetPmTimerInfo(){static const AcpiPmTimerInfo value{true,0x1808,false};return value;}
bool recoveryPanicAvailable=false;
uint8_t recoveryPanicBytes[]={0x00,0xab,0xff};
bool GuardRecoveryPanicSnapshot(GuardPanicSnapshot& out){
    out={};if(!recoveryPanicAvailable)return false;
    out={recoveryPanicBytes,42,3,0x11223344};return true;
}
bool GuardRecoveryPanicPreviousSnapshot(GuardPanicSnapshot& out){
    out={};if(!recoveryPanicAvailable)return false;
    out={recoveryPanicBytes,41,3,0x11223344};return true;
}
DellGpuVtdObservation gpuVtd{};
const DellGpuVtdObservation& DellGpuVtdObserveRead(){return gpuVtd;}
bool DellGpuVtdObserveDeferred(){return false;}
uint32_t BdwInspectPrivateBcsDma(){return 1;}
uint32_t BdwInspectPrivateRenderDma(){return 1;}
bool BdwObserveReservedGgtt(BdwGgttReservedPtes&){return false;}
bool BdwObserveRcsGgtt(BdwRcsGgttPtes&){return false;}
bool BdwObserveGopPtesLive(BdwGopPtes&){return false;}
bool BdwObserveGopBacking(BdwGopBacking&){return false;}
bool BdwObserveDisplayLive(BdwDisplaySnapshot&){return false;}
bool BdwObserveGgttSurvey(uint32_t,BdwGgttSurvey&){return false;}
bool BdwObserveForcewakeLive(BdwForcewakeAdapterResult&,bool,bool){return false;}
bool BdwTestTlbInvalidate(BdwForcewakeAdapterResult&){return false;}
bool BdwTestBcsReset(BdwForcewakeAdapterResult&){return false;}
bool BdwTestScratchTakeover(BdwForcewakeAdapterResult&,BdwScratchTakeoverResult&){return false;}
bool BdwTestBcsInitialize(BdwForcewakeAdapterResult&,BdwBcsInitResult&){return false;}
bool BdwTestPrivatePat(BdwForcewakeAdapterResult&,BdwPatTestResult&){return false;}
bool BdwTestRcsReset(BdwForcewakeAdapterResult&,BdwRcsResetTestResult&){return false;}
bool BdwTestRenderGtInit(BdwForcewakeAdapterResult&,BdwRenderGtInitResult&){return false;}
bool BdwTestRenderRun(BdwForcewakeAdapterResult&,BdwRenderRunResult&){return false;}
bool BdwTestRenderRepeat(BdwForcewakeAdapterResult&,BdwRenderRunResult&){return false;}
bool BdwTestRebasedRenderRun(BdwForcewakeAdapterResult&,BdwRenderRunResult&){return false;}
bool BdwTestBcsCopy(BdwForcewakeAdapterResult&,BdwBcsRunResult&){return false;}
bool BdwClearPriorScratch(BdwForcewakeAdapterResult&,BdwScratchTakeoverResult&){return false;}
BdwGopObservation gpuGop{};
const BdwGopObservation& BdwGopObserveRead(){return gpuGop;}
HdaObservation hdaObservation{};
const HdaObservation& HdaObserveRead(){return hdaObservation;}
NativeTscObservation tscObservation{};
const NativeTscObservation& NativeTscObserveRead(){return tscObservation;}
DellI2cIdResult DellI2cIdProbe(uint32_t& value){value=0;return DellI2cIdResult::Disabled;}
DellI2cIdStatus DellI2cIdProbeStatus(){return {};}
bool DellAudioProbeRead(DellAudioFirmwareSnapshot& out,const char*& reason){
    reason=audioProbePresent?"ok":"not provisioned";out.i2cBase0=0xfe103000;out.i2cBase1=0xfe104000;return audioProbePresent;
}
uint32_t AcpiInventoryCount(){return 1;}
std::string inventoryText;bool inventoryCaptured=false;
bool HwInventoryCaptured(){return inventoryCaptured;}
uint32_t HwInventoryBytes(){return inventoryCaptured?uint32_t(inventoryText.size()):0;}
uint32_t HwInventoryLines(){return 2;}
bool HwInventoryOverflow(){return false;}
uint32_t HwInventoryRead(uint32_t offset,char* out,uint32_t count){
    out[0]=0;if(!inventoryCaptured || offset>=inventoryText.size())return 0;
    const uint32_t n=std::min<uint32_t>(uint32_t(inventoryText.size())-offset,count-1);
    std::memcpy(out,inventoryText.data()+offset,n);out[n]=0;return n;
}
bool AcpiMmioMapValid(){return true;}
bool AcpiMmioContains(uint64_t address,uint32_t bytes){return address==0xfe103000 && bytes==4096;}
uint64_t classifiedAddress=0;uint32_t classifiedBytes=0;
bool AcpiClassifyBootRange(uint64_t address,uint32_t bytes,BootResourceClassification& result){classifiedAddress=address;classifiedBytes=bytes;result={2,false};return true;}
bool VmmInspectKernelAliases(uint64_t physical,KernelAliasMapping& a,KernelAliasMapping& b){a={true,21,0,physical};b=a;return true;}
uint32_t HdaRuntimeFailureStage(){return 0;}
uint32_t HdaRuntimeStreamFailureStage(){return 0;}
uint32_t HdaRuntimeStreamFailureDetail(){return 0;}
HdaDellQueueDiagnostics queueDiagnostics{};
HdaDellQueueDiagnostics HdaRuntimeQueueDiagnostics(){return queueDiagnostics;}
HdaRuntimeFaultSnapshot runtimeFaults{};
HdaRuntimeFaultSnapshot HdaRuntimeFaults(){return runtimeFaults;}
bool AcpiInventoryRead(uint32_t index,uint32_t offset,void* out,uint32_t bytes,AcpiSdtHeader& h){
    if(index || offset>1024 || bytes>1024-offset)return false;
    h={};h.length=1024;if(bytes)std::memset(out,0xab,bytes);return true;
}
AppSnapshotBootInfo snapshot;
WritableDesktopInfo writable;
WritableDesktopInfo WritableDesktopRead(){return writable;}
UsbSystemStatus UsbSystemRead(){return {};}
bool UsbSystemTiming(UsbStorageTiming*){return false;}
int UsbSystemBenchRead(uint64_t,void*,uint32_t){return -19;}
AhciReadOnlyStatus ahciStatus{};
AhciPortRegisters ahciRegisters{};
AhciObservation ahciObservation{};
AhciReadOnlyStatus AhciReadOnlyGetStatus(AhciPortRegisters* registers){
    if(registers)*registers=ahciRegisters;
    return ahciStatus;
}
AhciIoStats ahciIoStats{};
AhciIoStats AhciReadOnlyIoStats(){return ahciIoStats;}
uint64_t ahciSpinUs=100;
bool AhciReadOnlySetSpinUs(uint64_t us){if(us>2000)return false;ahciSpinUs=us;return true;}
uint64_t AhciReadOnlySpinUs(){return ahciSpinUs;}
AhciIrqStatus AhciReadOnlyIrqStatus(){AhciIrqStatus s;s.configured=s.active=true;s.vector=64;s.reason="MSI completion interrupts";return s;}
const AhciObservation& AhciObserveRead(){return ahciObservation;}
int AhciReadOnlySector(uint64_t lba,void* out){if(lba!=3)return -22;std::memset(out,0x5a,512);return 512;}
Vnode binaryNode{},markerNode{},desktopNode{},rtxNode{},effectiveMarkerNode{},payloadNode{};
bool binaryPresent=false,markerPresent=false,desktopPresent=false,rtxPresent=false,maintenancePresent=false,profilePresent=false,directory=false,statError=false;
std::string payload;
unsigned openNodes=0;
AppSnapshotBootInfo CompressedVfsAppSnapshotInfo(){return snapshot;}
extern "C" Vnode* VfsOpen(const char* path,int){
    if(!std::strcmp(path,"/boot/HWBULK.ELF")&&binaryPresent){++openNodes;return &binaryNode;}
    if(!std::strcmp(path,"/etc/hardware-bulk")&&markerPresent){++openNodes;return &markerNode;}
    if(!std::strcmp(path,"/boot/HWBULKZ.ELF")&&desktopPresent){++openNodes;return &desktopNode;}
    if(!std::strcmp(path,"/etc/rtx-update-signer")&&rtxPresent){++openNodes;return &rtxNode;}
    if((!std::strcmp(path,"/etc/hardware-maintenance")&&maintenancePresent) ||
       (!std::strcmp(path,"/etc/usb-profile-plan.pub")&&profilePresent)){++openNodes;return &effectiveMarkerNode;}
    if(!std::strcmp(path,"/etc/hardware-payload-id")&&!payload.empty()){++openNodes;return &payloadNode;}
    return nullptr;
}
int VfsStat(Vnode* node,VnodeStat* out){*out={};out->size=node==&payloadNode?payload.size():1;out->isDir=directory;return statError?-5:0;}
extern "C" void VfsClose(Vnode*){assert(openNodes);--openNodes;}
void VfsRelease(Vnode* node){VfsClose(node);}
extern "C" int VfsRead(Vnode* node,void* out,uint64_t len,uint64_t* off){
    if(node!=&payloadNode || *off>payload.size() || len>payload.size()-*off)return -5;
    std::memcpy(out,payload.data()+*off,len);*off+=len;
    return int(len);
}

void DebugChannelSend(const char* s){reply+=s;}
void DebugEpochCopy(char out[33]){std::memset(out,'a',32);out[32]=0;}
bool DebugEpochMatches(const char* s){return std::string(s)==std::string(32,'a');}
void DebugHandleCommand(const char* s,uint32_t n){assert(n==std::strlen(s));dispatched=s;}
const char* BuildGitHash(){return "test+build";}
const char* BuildDate(){return "now";}
bool AudioAvailable(){return false;}
DisplayPowerStatus DisplayPowerRead(){return {};}
void WmIdleInhibitRead(IdleInhibitSnapshot* out){
    *out={};out->activeWindows=1;out->activeInhibitors=2;out->hiddenWindows=1;out->hiddenInhibitors=1;out->reported=2;
    out->clients[0].wmId=3;out->clients[0].pid=77;out->clients[0].count=2;out->clients[0].visible=true;
    std::strcpy(out->clients[0].appId,"firefox");std::strcpy(out->clients[0].title,"Netflix \"x\"");
    out->clients[1].wmId=5;out->clients[1].pid=78;out->clients[1].count=1;std::strcpy(out->clients[1].appId,"chromium");}
bool DisplayPowerSetOn(bool on,uint32_t seconds){++backlightCalls;backlightSeconds=seconds;backlightOn=on;return false;}
bool DisplayPowerSetIdle(uint32_t seconds){++backlightCalls;backlightSeconds=seconds;return false;}
unsigned displayWakes=0;
int32_t DisplayIdleGet(){return 600;}
const char* DisplayIdleBackend(){return "backlight";}
bool DisplayIdleLit(){return true;}
bool DisplayIdleWake(const char*){++displayWakes;return true;}
uint32_t DebugPresenceCurrentPeer(){return 0;}
ShutdownPowerCapabilities ShutdownGetPowerCapabilities(){return {true,true,false,"acpi-io8","manual","firmware","S5 unavailable"};}
ShutdownAcStatus ShutdownGetAcStatus(){return {AcPowerSource::Unknown,false,false,false,~uint64_t{0}};}
const char* ShutdownRequestStatus(const char*){return "Safe to power off manually";}
void ShutdownRequestBlockers(const char*,ShutdownBlockerReport* out){
    *out={};std::strcpy(out->stage,"sigterm");std::strcpy(out->status,"Closing apps - no window: pulse\"audio pid 51; SIGKILL in 4 s, or Cancel");
    out->count=2;out->listed=1;out->nextSignalMs=3500;out->entries[0].pid=51;std::strcpy(out->entries[0].name,"pulse\"audio");
    if(powerVerb=="force_apps"){out->entries[0].inhibited=true;std::strcpy(out->entries[0].reason,"Saving \"document\"");}}
bool ShutdownCanForceApps(const char*){return powerVerb=="shutdown";}
bool ShutdownCanForceRestart(const char*){return powerVerb=="force_restart";}
ShutdownRequestInfo ShutdownRequestOrigin(const char*){return {true,ShutdownOrigin::Bridge,15};}
const char* ShutdownOriginName(ShutdownOrigin){return "bridge";}
bool ShutdownActiveRequest(char id[33],bool* restart){if(activeId.empty()){id[0]=0;return false;}std::memcpy(id,activeId.c_str(),33);if(restart)*restart=true;return true;}
RestartTrialChoice powerTrial=RestartTrialChoice::Default;
void ShutdownBridgeCommand(const char* id,const char* verb,char state[24],int* error,bool authenticated,RestartTrialChoice trial){assert(!authenticated);powerTrial=trial;++powerCalls;powerVerb=verb;powerId=id;std::strcpy(state,"ready");*error=std::strcmp(verb,"commit")?0:-95;}
uint32_t SmpGetCpuCount(){return 4;}
uint32_t PciBootInventoryCount(){return 2;}
uint32_t PciBootInventorySeen(){return 2;}
bool PciBootInventoryRead(uint32_t index,PciBootEntry* out){
    assert(out && index<2);*out={};out->device.bus=0;out->device.dev=index+2;
    out->device.vendorId=0x8086;out->device.deviceId=0x1616;
    out->device.classCode=3;out->device.bar[0]=0xf0000004;
    if(index==0)out->bdwGraphics={true,0x01c1,0xdd800001};
    if(index==1)out->pchWatchdog={true,0x1801,0x80};
    if(index==1 && pchPresent){out->device.dev=31;out->device.fn=0;out->device.deviceId=0x9cc3;}
    if(hdaPciPresent && index==1){out->device.dev=0x1b;out->device.deviceId=0x9ca0;
        out->device.classCode=4;out->device.subclass=3;out->device.bar[0]=0xf7418004;
        out->subsystemVendor=0x1028;out->subsystemDevice=0x0665;}
    out->command=7;return true;
}
extern "C" uint32_t PciConfigRead32(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t offset){
    assert(bus==0 && dev==31 && fn==0);return offset==0?0x9cc38086u:offset==0x40?0x1801u:offset==0xf0?0xfed1c001u:0x80u;
}
int DebugOverlayReadRange(uint32_t* cursor,char* out,uint32_t limit,uint32_t stride,uint32_t* total,uint32_t* dropped){
    *total=2;*dropped=0;if(*cursor>2)return -22;
    unsigned count=2-*cursor;if(count>limit)count=limit;
    for(unsigned i=0;i<count;++i)std::strcpy(out+i*stride,i?"next":"quote\" slash\\ newline\n");
    *cursor+=count;return count;
}
// Non-blocking reader (generic bridge binary logs): never busy here.
int DebugOverlayTryReadRange(uint32_t* cursor,char* out,uint32_t limit,uint32_t stride,uint32_t* total,uint32_t* dropped){
    return DebugOverlayReadRange(cursor,out,limit,stride,total,dropped);
}
}
bool handle(const std::string& command){reply.clear();dispatched.clear();return brook::DebugHardwareHandleCommand(command.c_str(),command.size());}
int main(){
    assert(handle("bridge hardware recovery-panic 0 0") && reply.find("No validated panic record")!=std::string::npos);
    brook::recoveryPanicAvailable=true;
    assert(handle("bridge hardware recovery-panic 0 3") && reply.find("\"sequence\":42")!=std::string::npos &&
           reply.find("\"crc32\":287454020")!=std::string::npos && reply.find("\"hex\":\"00abff\"")!=std::string::npos);
    assert(handle("bridge hardware recovery-panic 1 2") && reply.find("\"hex\":\"abff\"")!=std::string::npos);
    assert(handle("bridge hardware recovery-panic-previous 1 2") && reply.find("\"sequence\":41")!=std::string::npos &&
           reply.find("\"hex\":\"abff\"")!=std::string::npos);
    assert(handle("bridge hardware recovery-panic 3 1") && reply.find("Invalid byte range")!=std::string::npos);
    assert(handle("bridge hardware recovery-panic 0 513") && reply.find("Expected offset")!=std::string::npos);
    assert(!handle("bridge unrelated"));
    assert(handle("bridge hardware gpu-ggtt-survey 65536") && reply.find("\"sampled\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-ggtt-survey 1048577") && reply.find("\"sampled\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-ggtt-survey 65536x") && reply.find("\"sampled\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-display-state") && reply.find("\"sampled\":false")!=std::string::npos &&
           reply.find("\"ownership\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-forcewake-live") && reply.find("\"sampled\":false")!=std::string::npos &&
           reply.find("\"ownership\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-engines-live") && reply.find("\"sampled\":false")!=std::string::npos &&
           reply.find("\"ownership\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-scope-check") && reply.find("\"scope_attempted\":false")!=std::string::npos &&
           reply.find("\"scope_complete\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-tlb-test") && reply.find("\"completed\":false")!=std::string::npos &&
           reply.find("\"dma_authorized\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-scratch-takeover") && reply.find("\"pte_attempted\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-bcs-init-test") && reply.find("\"init_attempted\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-rcs-reset-test") && reply.find("\"attempted\":false")!=std::string::npos &&
           reply.find("\"reset_uncertain\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-rcs-gt-init") && reply.find("\"completed\":false")!=std::string::npos &&
           reply.find("\"writes\":0")!=std::string::npos);
    assert(handle("bridge hardware gpu-rcs-run-test") && reply.find("\"attempted\":false")!=std::string::npos &&
           reply.find("\"uncertain\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-rcs-rebase-test") && reply.find("\"rebased\":true")!=std::string::npos);
    assert(handle("bridge hardware gpu-clear-prior-scratch") && reply.find("\"pte_attempted\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-bcs-reset-test") && reply.find("\"completed\":false")!=std::string::npos &&
           reply.find("\"dma_authorized\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-gop-plan") && reply.find("\"planned\":false")!=std::string::npos && reply.find("first_index")==std::string::npos);
    brook::gpuGop.otherEnginesRequested=true;brook::gpuGop.wake.otherEnginesSampled=true;
    for(unsigned i=0;i<3;++i){brook::gpuGop.wake.other[i].sampled=true;brook::gpuGop.wake.other[i].first.head=i+10;}
    assert(handle("bridge hardware gpu-gop-plan") && reply.find("\"other_engines_sampled\":true")!=std::string::npos &&
        reply.find("\"name\":\"rcs0\"")!=std::string::npos && reply.find("\"name\":\"vcs0\"")!=std::string::npos &&
        reply.find("\"name\":\"vecs0\"")!=std::string::npos && reply.find("\"head\":12")!=std::string::npos && reply.back()=='\n');
    brook::gpuGop.patRequested=brook::gpuGop.patPageAdmitted=brook::gpuGop.wake.patSampled=true;
    brook::gpuGop.wake.patLo=0x1234;brook::gpuGop.wake.patHi=0x5678;
    assert(handle("bridge hardware gpu-gop-plan") && reply.find("\"pat_sampled\":true")!=std::string::npos &&
        reply.find("\"pat_lo\":4660")!=std::string::npos && reply.find("\"pat_hi\":22136")!=std::string::npos);
    brook::gpuGop={};
    assert(handle("bridge hardware gpu-vtd") && reply.find("\"sampled\":false")!=std::string::npos && reply.find("global_status")==std::string::npos);
    brook::gpuVtd.sampled=true;brook::gpuVtd.status={0x10,0x80000000,32,0x80000001,true};
    assert(handle("bridge hardware gpu-vtd") && reply.find("\"translation_enabled\":true")!=std::string::npos &&
        reply.find("\"protected_memory_sampled\":true")!=std::string::npos && reply.find("\"protected_memory\":2147483649")!=std::string::npos);
    assert(handle("bridge hardware gpu-bcs-dma-check") && reply.find("\"snapshot_ok\":false")!=std::string::npos &&
        reply.find("\"dma_authorized\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-rcs-dma-check") && reply.find("\"snapshot_ok\":false")!=std::string::npos &&
        reply.find("\"gpu_rcs_dma_snapshot_api\":1")!=std::string::npos && reply.find("\"dma_authorized\":false")!=std::string::npos);
    assert(handle("bridge hardware gpu-bcs-ggtt") && reply.find("\"sampled\":false")!=std::string::npos &&
        reply.find("\"ownership\":false")!=std::string::npos);
    assert(handle("bridge hardware caps") && reply.find("\"hardware_api\":1")!=std::string::npos);
    assert(reply.find("\"payload_id\":null")!=std::string::npos);
    brook::payload="dell-recovery.test\n";
    assert(handle("bridge hardware caps") && reply.find("\"payload_id\":\"dell-recovery.test\"")!=std::string::npos);
    assert(!brook::openNodes);
    brook::payload="invalid\nmarker\n";
    assert(handle("bridge hardware caps") && reply.find("\"payload_id\":null")!=std::string::npos);
    assert(!brook::openNodes);
    brook::payload.clear();
    assert(handle("bridge hardware usb-reset") && reply.find("\"available\":false")!=std::string::npos);
    brook::UsbBootReportReset(0x8086,0x9cb1,8,2,2,0x11,0x11,true,10002);
    assert(handle("bridge hardware usb-reset") && reply.find("\"phase\":8")!=std::string::npos &&
        reply.find("\"error\":2")!=std::string::npos && reply.find("\"status_now_valid\":true")!=std::string::npos);
    assert(handle("bridge hardware caps"));
    assert(reply.find("\"panic_transport\":false")!=std::string::npos);
    assert(reply.find("\"pci_inventory_api\":1")!=std::string::npos);
    assert(reply.find("\"backlight_api\":1")!=std::string::npos);
    assert(reply.find("\"writable_desktop_api\":1")!=std::string::npos);
    assert(handle("bridge hardware native-tsc-observe") && reply.find("\"requested\":false")!=std::string::npos);
    brook::tscObservation.requested=true;brook::tscObservation.samples[2]=123456;
    assert(handle("bridge hardware native-tsc-observe") && reply.find("\"samples\":[0,0,123456,0,0]")!=std::string::npos);
    brook::tscObservation.coreCount=1;brook::tscObservation.cores[0].cpu=1;
    brook::tscObservation.cores[0].interval.lower=-12;brook::tscObservation.cores[0].interval.upper=34;
    assert(handle("bridge hardware native-tsc-observe") && reply.find("\"lower\":-12,\"upper\":34")!=std::string::npos);
    brook::ahciStatus.ready=true;std::strcpy(brook::ahciStatus.serial,"serial-123");
    assert(handle("bridge hardware ahci-ro") && reply.find("\"serial\":\"serial-123\"")!=std::string::npos &&
           reply.find("\"port_registers\":null")!=std::string::npos);
    brook::ahciRegisters={true,0x4017,0x200,0x633,0x10000};
    brook::ahciIoStats.waits=7;brook::ahciIoStats.irqWakes=5;
    assert(handle("bridge hardware ahci-ro") && reply.find("\"irq_active\":true")!=std::string::npos &&
           reply.find("\"waits\":7")!=std::string::npos && reply.find("\"irq_wakes\":5")!=std::string::npos &&
           reply.find("\"vector\":64")!=std::string::npos &&
           reply.find("\"port_registers\":{\"pxcmd\":16407,\"pxsctl\":512,\"pxssts\":1587,\"pxserr\":65536}")!=std::string::npos);
    assert(handle("bridge hardware ahci-spin-us 20") && reply.find("\"applied\":true")!=std::string::npos &&
           reply.find("\"spin_us\":20")!=std::string::npos);
    assert(handle("bridge hardware ahci-spin-us 5000") && reply.find("\"applied\":false")!=std::string::npos &&
           reply.find("\"spin_us\":20")!=std::string::npos);
    assert(handle("bridge hardware ahci-spin-us x") && reply.find("\"applied\":false")!=std::string::npos);
    assert(handle("bridge hardware ahci-sector 3") && reply.find("5a5a5a5a")!=std::string::npos);
    assert(handle("bridge hardware ahci-sector 4") && reply.find("ahci_ro_error")!=std::string::npos);
    assert(handle("bridge hardware ahci") && reply.find("ahci_observe_api")!=std::string::npos);
    // Explicit display wake needs an authenticated operator (none here);
    // status is read-only and names the backend.
    assert(handle("bridge hardware display wake") && !brook::displayWakes &&
           reply.find("Authenticated operator required")!=std::string::npos);
    assert(handle("bridge hardware display status") && !brook::displayWakes &&
           reply.find("\"backend\":\"backlight\"")!=std::string::npos && reply.find("\"idle_seconds\":600")!=std::string::npos);
    assert(handle("bridge hardware backlight status") && !backlightCalls && reply.find("\"available\":false")!=std::string::npos);
    assert(reply.find("\"idle_inhibit\":{\"inhibited\":false,\"checked_ms\":0,\"windows\":1,\"inhibitors\":2,\"hidden_windows\":1,\"hidden_inhibitors\":1,\"clients\":[{\"wm\":3,\"pid\":77,\"count\":2,\"visible\":true,\"app_id\":\"firefox\",\"title\":\"Netflix \\\"x\\\"\"},{\"wm\":5,\"pid\":78,\"count\":1,\"visible\":false,\"app_id\":\"chromium\",\"title\":\"\"}]}")!=std::string::npos);
    assert(handle("bridge hardware backlight off 10") && backlightCalls==1 && backlightSeconds==10 && !backlightOn);
    assert(reply.find("\"ok\":false")!=std::string::npos);
    assert(handle("bridge hardware backlight on") && backlightCalls==2 && backlightOn);
    assert(handle("bridge hardware backlight idle 300") && backlightCalls==3 && backlightSeconds==300);
    for(const auto* bad:{"off","off -1","off 61","off 1 more","idle 86401","idle 4294967296","unknown"}){
        assert(handle(std::string("bridge hardware backlight ")+bad));assert(backlightCalls==3 && reply.find("\"ok\":false")!=std::string::npos);
    }
    assert(handle("bridge hardware pci 0 1"));
    assert(reply.find("\"source\":\"boot_snapshot\"")!=std::string::npos);
    assert(reply.find("\"vendor_id\":32902")!=std::string::npos);
    assert(reply.find("\"raw_bars\":[4026531844,0,0,0,0,0]")!=std::string::npos);
    assert(reply.find("\"bdw_firmware_graphics\":{\"graphics_control_raw\":449,\"stolen_base_raw\":3716153345,\"aperture_control_raw\":0}")!=std::string::npos);
    assert(reply.find("\"bdw_stolen_range\":{\"valid\":true,\"base\":3716153344,\"size\":33554432,\"end_exclusive\":3749707776")!=std::string::npos);
    assert(brook::classifiedAddress==0xdd800000ull && brook::classifiedBytes==33554432);
    assert(reply.find("\"boot_map_classified\":true,\"boot_map_types\":2,\"boot_map_unreported\":false")!=std::string::npos);
    assert(reply.find("\"next_cursor\":1")!=std::string::npos && reply.find("\"more\":true")!=std::string::npos);
    assert(handle("bridge hardware pci 1 16") && reply.find("\"device\":3")!=std::string::npos && reply.find("\"more\":false")!=std::string::npos);
    assert(reply.find("bdw_firmware_graphics")==std::string::npos);
    assert(reply.find("\"pch_watchdog_pci\":{\"raw_40\":6145,\"raw_44\":128}")!=std::string::npos);
    assert(handle("bridge hardware pch-watchdog-pci") && reply.find("pch_watchdog_error")!=std::string::npos);
    assert(handle("bridge hardware pch-watchdog-status") && reply.find("pch_watchdog_error")!=std::string::npos && pchPortReads==0 && pchSmiReads==0);
    pchPresent=true;
    assert(handle("bridge hardware pch-watchdog-pci") && reply.find("\"live_raw_40\":6145,\"live_raw_44\":128,\"changed\":false")!=std::string::npos);
    assert(reply.find("\"rcba_config_stable\":true,\"rcba_config\":4275159041")!=std::string::npos);
    assert(handle("bridge hardware pch-watchdog-status") && reply.find("\"pmbase\":6144,\"control\":6248,\"status2\":6246,\"timer\":6258,\"smi_enable\":8193")!=std::string::npos && pchPortReads==3 && pchSmiReads==2);
    pchPresent=false;
    assert(handle("bridge hardware pci 2 16") && reply.find("\"devices\":[]")!=std::string::npos);
    for(const auto* bad:{"0 0","0 17","3 1","4294967296 1","0 1 more","0 -1"}){
        assert(handle(std::string("bridge hardware pci ")+bad));assert(reply.find("pci_error")!=std::string::npos);
    }
    assert(handle("bridge hardware acpi-info") && reply.find("\"tables\":1")!=std::string::npos);
    assert(handle("bridge hardware inventory-info") && reply.find("\"captured\":false,\"bytes\":0")!=std::string::npos);
    assert(handle("bridge hardware inventory 0 16") && reply.find("hw_inventory_error")!=std::string::npos);
    brook::inventoryCaptured=true;brook::inventoryText="pci 00:00.0 \"x\"\nline2\n";
    assert(handle("bridge hardware inventory-info") && reply.find("\"bytes\":22,\"lines\":2")!=std::string::npos);
    assert(handle("bridge hardware inventory 0 4096") && reply.find("\"text\":\"pci 00:00.0 \\\"x\\\"\\u000aline2\\u000a\"")!=std::string::npos);
    assert(reply.find("\"more\":false")!=std::string::npos && reply.find("\"next_offset\":22")!=std::string::npos);
    assert(handle("bridge hardware inventory 4 3") && reply.find("\"text\":\"00:\"")!=std::string::npos && reply.find("\"more\":true")!=std::string::npos);
    assert(handle("bridge hardware inventory 22 1") && reply.find("\"bytes\":0")!=std::string::npos);
    for(const auto* bad:{"0 0","0 4097","23 1","0","0 1 x"}){
        assert(handle(std::string("bridge hardware inventory ")+bad));assert(reply.find("hw_inventory_error")!=std::string::npos);
    }
    brook::inventoryCaptured=false;
    assert(handle("bridge hardware dell-i2c-id start") && reply.find("\"result\":\"disabled\"")!=std::string::npos);
    assert(handle("bridge hardware dell-i2c-id status") && reply.find("\"started\":false")!=std::string::npos);
    assert(handle("bridge hardware dell-audio-firmware") && reply.find("\"ok\":false")!=std::string::npos);
    assert(handle("bridge hardware dell-hda-observe") && reply.find("\"requested\":false")!=std::string::npos);
    assert(handle("bridge hardware dell-hda-stream") && reply.find("\"hda_stream_api\":1")!=std::string::npos && reply.find("\"requested\":false")!=std::string::npos);
    brook::hdaObservation.requested=true;brook::hdaObservation.session.completed=2;
    brook::hdaObservation.session.values[0]=123;brook::hdaObservation.session.values[1]=456;
    assert(handle("bridge hardware dell-hda-observe") && reply.find("\"values\":[123,456]")!=std::string::npos);
    brook::queueDiagnostics.enabled=true;brook::queueDiagnostics.startupGapBytes=5184;
    brook::queueDiagnostics.emptyAfterBytes=1200;brook::queueDiagnostics.publishedBytes=4096;
    assert(handle("bridge hardware dell-hda-queue") && reply.find("\"enabled\":true")!=std::string::npos &&
           reply.find("\"startup_gap_bytes\":5184")!=std::string::npos &&
           reply.find("\"empty_after_bytes\":1200")!=std::string::npos &&
           reply.find("\"published_bytes\":4096")!=std::string::npos);
    assert(reply.find("\"fault_count\":0")!=std::string::npos && reply.find("\"last_fault\":null")!=std::string::npos);
    brook::runtimeFaults.count=1;{auto& f=brook::runtimeFaults.last;f.recorded=true;f.ordinal=1;f.stage=brook::HdaDellFaultStage::Service;
        f.reason=brook::HdaDellFaultReason::ServiceLate;f.atFault.valid=true;f.atFault.status=8;f.atFault.control=0x100002;f.recoverable=true;}
    brook::runtimeFaults.recovery.enabled=true;brook::runtimeFaults.recovery.budget=3;brook::runtimeFaults.clockFailReason=3;
    assert(handle("bridge hardware dell-hda-queue") && reply.find("\"fault_count\":1")!=std::string::npos &&
           reply.find("\"first_fault\":null")!=std::string::npos && reply.find("\"reason\":\"service-late\"")!=std::string::npos &&
           reply.find("\"fifoe\":true")!=std::string::npos && reply.find("\"sdctl\":1048578")!=std::string::npos &&
           reply.find("\"recoverable\":true")!=std::string::npos && reply.find("\"after_stop\":{\"valid\":false")!=std::string::npos);
    assert(handle("bridge hardware dell-hda-runtime") && reply.find("\"fault_reason\":\"service-late\"")!=std::string::npos &&
           reply.find("\"restart_refused\":0")!=std::string::npos && reply.find("\"fail_reason\":3")!=std::string::npos &&
           reply.find("\"recovery\":{\"enabled\":true")!=std::string::npos && reply.find("\"budget\":3")!=std::string::npos);
    assert(handle("bridge hardware dell-hda-memory") && reply.find("\"present\":false")!=std::string::npos);
    hdaPciPresent=true;
    assert(handle("bridge hardware dell-hda-memory") && reply.find("\"present\":true")!=std::string::npos &&
           reply.find("\"base\":4148264960")!=std::string::npos && reply.find("\"matches\":true")!=std::string::npos &&
           reply.find("\"mtrr_type\":0")!=std::string::npos);
    hdaPciPresent=false;
    audioProbePresent=true;
    assert(handle("bridge hardware dell-audio-firmware") && reply.find("\"i2c_base0_mmio_declared\":true")!=std::string::npos &&
           reply.find("\"i2c_base1_mmio_declared\":false")!=std::string::npos && reply.find("\"types\":2")!=std::string::npos &&
           reply.find("\"i2c_base0_kernel_aliases\":{\"valid\":true")!=std::string::npos &&
           reply.find("\"current_cpu_memory_types\":{\"valid\":true")!=std::string::npos);
    assert(handle("bridge hardware acpi 0 4 2") && reply.find("\"hex\":\"abab\"")!=std::string::npos);
    assert(handle("bridge hardware acpi 0 0 512"));
    assert(reply.find("\"hex\":\""+[](){std::string s;for(int i=0;i<512;++i)s+="ab";return s;}()+"\"")!=std::string::npos);
    for(const auto* bad:{"0 0 513","1 0 1","0 1024 1","0 0 -1","0 0 1 extra","4294967296 0 0"}){
        assert(handle(std::string("bridge hardware acpi ")+bad) && reply.find("acpi_error")!=std::string::npos);
    }
    assert(handle("bridge hardware caps"));
#if defined(BROOK_SSD_AUTO_RECOVERY)
    assert(reply.find("\"power_api\":0")!=std::string::npos && reply.find("\"recovery_only\":true")!=std::string::npos);
#else
    assert(reply.find("\"power_api\":1")!=std::string::npos && reply.find("\"power_off\":false")!=std::string::npos);
#endif
    assert(reply.find("\"bulk_helper_api\":0")!=std::string::npos && !brook::openNodes);
    brook::binaryPresent=true;
    assert(handle("bridge hardware caps") && reply.find("\"bulk_helper_api\":0")!=std::string::npos && !brook::openNodes);
    brook::markerPresent=true;
    brook::maintenancePresent=true;
#if defined(BROOK_SSD_AUTO_RECOVERY)
    assert(handle("bridge hardware caps") && reply.find("\"bulk_helper_api\":0")!=std::string::npos && !brook::openNodes);
#else
    assert(handle("bridge hardware caps") && reply.find("\"bulk_helper_api\":1")!=std::string::npos && !brook::openNodes);
    assert(reply.find("\"frame_helper_actions\":[\"frame\"]") != std::string::npos);
    brook::profilePresent = true;
    assert(handle("bridge hardware caps") && reply.find("\"frame_helper_actions\":[]") != std::string::npos && !brook::openNodes);
    brook::rtxPresent = true;
    assert(handle("bridge hardware caps") && reply.find("\"frame_helper_actions\":[]") != std::string::npos &&
           reply.find("\"raw_frame_transfer\":false") != std::string::npos && !brook::openNodes);
    brook::desktopPresent = true;
    assert(handle("bridge hardware caps") && reply.find("\"frame_helper_actions\":[\"framez\"]") != std::string::npos &&
           !brook::openNodes);
    brook::markerPresent = false;
    brook::binaryPresent = false;
    assert(handle("bridge hardware caps") && reply.find("\"frame_helper_actions\":[\"framez\"]") != std::string::npos &&
           reply.find("\"bulk_helper_api\":0") != std::string::npos && !brook::openNodes);
    brook::rtxPresent = false;
    assert(handle("bridge hardware caps") && reply.find("\"frame_helper_actions\":[]") != std::string::npos &&
           !brook::openNodes);
    brook::markerPresent = true;
    brook::binaryPresent = true;
    brook::desktopPresent = false;
#endif
    brook::directory=true;
    assert(handle("bridge hardware caps") && reply.find("\"bulk_helper_api\":0")!=std::string::npos && !brook::openNodes);
    brook::directory=false;brook::statError=true;
    assert(handle("bridge hardware caps") && reply.find("\"bulk_helper_api\":0")!=std::string::npos && !brook::openNodes);
    brook::statError=false;brook::snapshot.configured=true;brook::snapshot.sourceClosed=true;
    brook::snapshot.error=brook::AppSnapshotBootError::Hash;
    assert(handle("bridge hardware caps") && reply.find("\"ready\":false")!=std::string::npos);
    brook::snapshot.error=brook::AppSnapshotBootError::None;brook::snapshot.ready=true;brook::snapshot.bytes=1234;
    assert(handle("bridge hardware caps") && reply.find("\"ready\":true")!=std::string::npos && reply.find("\"bytes\":1234")!=std::string::npos);
    const std::string request(32,'1'),boot(32,'a');
    assert(handle("bridge hardware power "+request+" shutdown "+boot) && powerCalls==1 && powerVerb=="shutdown");
    assert(reply.find("\"stage\":\"sigterm\"")!=std::string::npos);
    assert(reply.find("\"blocker_count\":2,\"next_signal_ms\":3500,\"blockers\":[{\"pid\":51,\"name\":\"pulse\\\"audio\",\"window\":false,\"service\":false}]}")!=std::string::npos);
    assert(reply.find("\"force_restart_available\":false")!=std::string::npos);
    assert(reply.find("\"status\":\"Closing apps - no window: pulse\\\"audio pid 51; SIGKILL in 4 s, or Cancel\"")!=std::string::npos);
    assert(reply.find("\"force_apps_available\":true")!=std::string::npos);
    assert(reply.find("\"origin\":\"bridge\",\"auto_force_close_s\":15")!=std::string::npos);
    assert(handle("bridge hardware power "+request+" force_apps "+boot) && powerCalls==2 && powerVerb=="force_apps");
    assert(reply.find("\"inhibited\":true,\"reason\":\"Saving \\\"document\\\"\"")!=std::string::npos);
    assert(reply.find("\"force_apps_available\":false")!=std::string::npos);
    assert(handle("bridge hardware power "+request+" commit "+boot) && powerCalls==3 && reply.find("\"error\":-95")!=std::string::npos);
    assert(handle("bridge hardware power "+request+" retry "+boot) && powerCalls==4 && powerVerb=="retry");
    assert(handle("bridge hardware power "+request+" force_power_off "+boot) && powerCalls==5 && powerVerb=="force_power_off");
    assert(handle("bridge hardware power "+request+" force_restart "+boot) && powerCalls==6 && powerVerb=="force_restart");
    // A restart may carry its trial choice; anything else after the boot id is refused.
    assert(handle("bridge hardware power "+request+" force_restart "+boot+" trial=fallback") && powerCalls==7 &&
           brook::powerTrial==brook::RestartTrialChoice::Fallback);
    assert(handle("bridge hardware power "+request+" force_restart "+boot+" trial=later") && powerCalls==7 &&
           reply.find("power_error")!=std::string::npos);
    assert(handle("bridge hardware power "+request+" force_restart "+boot+" extra") && powerCalls==7);
    powerCalls=6;
    {   // int30j: act on a stuck request whose ID was lost
        const std::string fresh(32,'7');
        assert(handle("bridge hardware power "+fresh+" active "+boot) && powerCalls==6 && reply.find("\"state\":\"none\"")!=std::string::npos);
        assert(reply.find("\"active_request_id\":null")!=std::string::npos && reply.find("\"request_id\":\""+fresh+"\"")!=std::string::npos);
        activeId=std::string(32,'5');
        assert(handle("bridge hardware power "+fresh+" active "+boot) && powerCalls==7 && powerVerb=="power_status" && powerId==activeId);
        assert(reply.find("\"active_request_id\":\""+activeId+"\"")!=std::string::npos && reply.find("\"request_id\":\""+fresh+"\"")!=std::string::npos);
        assert(handle("bridge hardware power "+fresh+" cancel_active "+boot) && powerCalls==8 && powerVerb=="cancel" && powerId==activeId);
        assert(handle("bridge hardware power "+fresh+" force_active "+boot) && powerCalls==9 && powerVerb=="force_apps" && powerId==activeId);
        powerVerb="force_restart";   // the stub's ShutdownCanForceRestart: a restart is closing
        assert(handle("bridge hardware power "+fresh+" force_active "+boot) && powerCalls==10 && powerVerb=="force_restart");   // restart closing: escalates the restart
        activeId.clear();
    }
    powerCalls=3;
    for(const auto& bad : {"bridge hardware power short shutdown "+boot,"bridge hardware power "+request+" exec "+boot,"bridge hardware power "+request+" restart "+std::string(32,'b'),"bridge hardware power "+request+" restart "+boot+" more"}){
        assert(handle(bad) && powerCalls==3);
    }
    assert(handle("bridge guard "+std::string(32,'a')+" mem") && dispatched=="mem");
    for(const auto& command:{std::string("bridge guard short"),"bridge guard "+std::string(32,'b')+" mem","bridge guard "+std::string(32,'a')+" @1 mem","bridge guard "+std::string(32,'a')+" bridge guard "+std::string(32,'a')+" mem"}){
        assert(handle(command));assert(dispatched.empty());assert(reply.find("boot_error")!=std::string::npos);
    }
    assert(handle("bridge hardware logs 0 64"));
    assert(reply.find("quote\\\" slash\\\\ newline\\u000a")!=std::string::npos);
    assert(reply.find("\"next_cursor\":2")!=std::string::npos);
    for(const auto* bad:{"0 0","0 65","4294967296 1","2 1 more","3 1","-1 2"}){
        assert(handle(std::string("bridge hardware logs ")+bad));assert(reply.find("logs_error")!=std::string::npos);
    }
    reply.clear();brook::BridgeReplyBuffer<brook::DebugChannelSend> r;
    const std::string longText(2000,'x');r.quoted(longText.c_str());r.send();assert(reply=='"'+longText+'"');
}

namespace brook {
void ShutdownRestartPending(RestartReason) {}
ShutdownRestartStatus ShutdownRestartPromptStatus(const char*) {return {};}
}
