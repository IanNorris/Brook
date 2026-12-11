#include "process.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>
#include "fatfs_glue.h"
#include "device_storage_policy.h"
#include "klog.h"
#include "vfs.h"
#include "diskio.h"
namespace {bool readOnly=true,roError=false,failWrite=false;unsigned writes=0;bool barrier=false;
bool lease=false;
unsigned espWrites=0, espFlushes=0;
bool espFault=false;
brook::Device* espDevice=nullptr;
constexpr uint64_t EspToken=47;
uint8_t logDrive=6;
unsigned logAttempts=0,ringEntries=0;
char diagnosticLine[256]{};
brook::Process logger;
thread_local brook::Process* current;}
namespace brook {
extern "C" bool DeviceIsRegistered(Device* d){return d && d->priv;}
extern "C" int DeviceFlush(Device*){return 0;}
DeviceWriteResult DeviceWriteWithAdmission(Device*,uint64_t,const void*,uint64_t n){if (lease) return {-30, DeviceWriteAdmission::ExtentLease};
    if (barrier) return {-30, DeviceWriteAdmission::ShutdownBarrier};
    ++writes;
    return {failWrite?-5:int(n), DeviceWriteAdmission::Admitted};}
bool DeviceOwnsGenericEspWriter(Device* device, uint64_t writer) {
    return espDevice && device == espDevice && writer == EspToken;
}
int DeviceWriteGenericEsp(Device* device, uint64_t writer, uint64_t offset, const void*, uint64_t bytes) {
    assert(device == espDevice && writer == EspToken && offset == 512 && bytes == 512);
    ++espWrites;
    return espFault ? -30 : int(bytes);
}
int DeviceFlushGenericEsp(Device* device, uint64_t writer) {
    assert(device == espDevice && writer == EspToken);
    ++espFlushes;
    return 0;
}
uint32_t DeviceCountRaw(){return 2;}
bool DeviceRegistryCorrupted(){return false;}
void DeviceDumpRegistry(){}
const char* FatFsCurrentWritePath(){return "/VOLATILE.DAT";}
extern "C" void KPrintf(const char* pattern,...) {
    va_list args;
    va_start(args,pattern);
    std::vsnprintf(diagnosticLine,sizeof(diagnosticLine),pattern,args);
    va_end(args);
}
extern "C" void SerialPrintf(const char*, ...) {}
extern "C" void SerialPuts(const char*) {}
uint64_t ApicTickCount() { return 1; }
bool DebugChannelConnected() { return false; }
void DebugChannelSend(const char*) {}
void DebugOverlayPuts(const char*) { ++ringEntries; }
Process* ProcessCurrent() { return current; }
extern "C" Vnode* VfsOpen(const char*, int) {
    static Vnode vnode{};
    return &vnode;
}
extern "C" int VfsWrite(Vnode*, const void*, uint64_t n, uint64_t* offset) {
    ++logAttempts;
    BYTE sector[512]{};
    if (disk_write(logDrive, sector, 0, 1) != RES_OK) return -5;
    *offset += n;
    return int(n);
}
int VfsSync(Vnode*) { return FatFsFlushDrive(logDrive); }

}
int main(){
    using namespace brook;
    BlockDeviceOps ops{[](Device*,uint64_t,void*,uint64_t n){return int(n);},
        [](Device*,uint64_t,const void*,uint64_t n){return int(n);},
        [](Device*,uint32_t command,void*){return command==DEVICE_IOCTL_READ_ONLY?(roError?-5:readOnly?1:0):-95;},
        nullptr,[](Device*)->uint64_t{return 1024;},[](Device*)->uint32_t{return 512;}};
    Device a{reinterpret_cast<DeviceOps*>(&ops),"a",DeviceType::Block,&ops};
    Device b{reinterpret_cast<DeviceOps*>(&ops),"b",DeviceType::Block,&ops};
    Device c{reinterpret_cast<DeviceOps*>(&ops),"c",DeviceType::Block,&ops};
    bool ro=false;assert(!FatFsAcquireDrive(0,&ro));
    assert(FatFsBindDrive(0,&a));assert(FatFsAcquireDrive(0,&ro) && ro);
    assert(disk_status(0)==STA_PROTECT && disk_initialize(0)==STA_PROTECT);
    char data[512]{};assert(disk_write(0,reinterpret_cast<BYTE*>(data),0,1)==RES_WRPRT && !writes);
    assert(!FatFsBindDrive(0,&b) && !FatFsAcquireDrive(0,&ro));
    assert(FatFsBindDrive(0,&a)); // same-device bind cannot invalidate FILs
    assert(FatFsBindDrive(1,&a) && FatFsAcquireDrive(1,&ro) && ro); // alias retains device policy
    FatFsReleaseDrive(1);FatFsReleaseDrive(0);
    readOnly=false;assert(FatFsBindDrive(0,&b) && FatFsAcquireDrive(0,&ro) && !ro);
    assert(!disk_status(0) && disk_write(0,reinterpret_cast<BYTE*>(data),0,1)==RES_OK && writes==1);
    FatFsReleaseDrive(0);
    Device diagnostic{reinterpret_cast<DeviceOps*>(&ops),"diagnostic",DeviceType::Block,&ops};
    assert(!FatFsBindBootReadOnlyDrive(4,&b)); // No conflicting writable FAT attachment.
    assert(FatFsBindBootReadOnlyDrive(4,&diagnostic) && FatFsAcquireDrive(4,&ro) && ro);
    assert(!FatFsBindDrive(4,&diagnostic) && !FatFsBindDrive(5,&diagnostic));
    assert(FatFsBindBootReadOnlyDrive(5,&diagnostic) && FatFsAcquireDrive(5,&ro) && ro);
    assert(disk_write(5,reinterpret_cast<BYTE*>(data),0,1)==RES_WRPRT && writes==1);
    FatFsReleaseDrive(5);FatFsReleaseDrive(4);
    assert(!FatFsAcquirePrivateBootWriter(4,&diagnostic)); // read-only aliases still exist
    Device journal{reinterpret_cast<DeviceOps*>(&ops),"feature-esp",DeviceType::Block,&ops};
    assert(FatFsBindBootReadOnlyDrive(9,&journal));
    assert(FatFsAcquirePrivateBootWriter(9,&journal));
    assert(!FatFsAcquireDrive(9,&ro) && !FatFsBindDrive(3,&journal));
    FatFsReleaseDrive(9);
    assert(!FatFsAcquireDrive(9,&ro));
    assert(!FatFsDriveReadOnly(9));
    FatFsReleasePrivateBootWriter(9);
    assert(FatFsAcquireDrive(9,&ro) && ro);
    FatFsReleaseDrive(9);

    Device generic{reinterpret_cast<DeviceOps*>(&ops),"generic-esp",DeviceType::Block,&ops};
    espDevice = &generic;
    assert(!FatFsAcquireGenericEspWriter(9,&generic,EspToken)); // existing read-only attachment
    assert(FatFsAcquireGenericEspWriter(8,&generic,EspToken));
    assert(FatFsBoundDevice(8) == &generic);
    assert(!FatFsAcquireGenericEspWriter(7,&generic,EspToken));
    assert(!FatFsBindDrive(8,&generic) && !FatFsBindDrive(7,&generic));
    assert(!FatFsAcquireDrive(8,&ro) && !FatFsAcquirePrivateBootWriter(8,&generic));
    FatFsReleaseDrive(8);
    FatFsReleaseGenericEspWriter(8,EspToken+1);
    assert(!FatFsAcquireDrive(8,&ro) && FatFsBoundDevice(8) == &generic);
    assert(disk_read(8,reinterpret_cast<BYTE*>(data),1,1)==RES_OK);
    assert(disk_write(8,reinterpret_cast<BYTE*>(data),1,1)==RES_OK);
    assert(disk_ioctl(8,CTRL_SYNC,nullptr)==RES_OK && espFlushes==1);
    espFault=true;
    assert(disk_write(8,reinterpret_cast<BYTE*>(data),1,1)==RES_ERROR);
    espFault=false;
    assert(disk_ioctl(8,CTRL_SYNC,nullptr)==RES_ERROR); // metadata loss remains sticky
    FatFsReleaseGenericEspWriter(8,EspToken);
    assert(!FatFsBoundDevice(8) && !FatFsAcquireDrive(8,&ro));
    assert(FatFsAcquireGenericEspWriter(8,&generic,EspToken));
    assert(disk_ioctl(8,CTRL_SYNC,nullptr)==RES_OK);
    FatFsReleaseGenericEspWriter(8,EspToken);
    assert(espWrites==2 && espFlushes==3 && writes==1);

    // Aliases stay disqualifying even after a normal mount is released.
    assert(!FatFsBindExclusiveDrive(2,&a));assert(!FatFsBindExclusiveDrive(0,&c));
    roError=true;assert(!FatFsBindExclusiveDrive(2,&c));roError=false;
    const pid_t child=fork();assert(child>=0);
    if(!child) {
        std::atomic<unsigned> ready{0};std::atomic<bool> go{false};bool x=false,y=false;
        auto race=[&](unsigned slot,bool& result) {++ready;while(!go.load())std::this_thread::yield();result=FatFsBindExclusiveDrive(slot,&c);};
        std::thread first(race,2,std::ref(x)),second(race,3,std::ref(y));
        while(ready.load()!=2)std::this_thread::yield();
        go=true;first.join();second.join();
        assert(x!=y);_exit(0);
    }
    int childStatus=0;assert(waitpid(child,&childStatus,0)==child && WIFEXITED(childStatus) && !WEXITSTATUS(childStatus));
    const pid_t mixedChild=fork();assert(mixedChild>=0);
    if(!mixedChild) {
        std::atomic<unsigned> ready{0};std::atomic<bool> go{false};bool x=false,y=false;
        std::thread first([&]{++ready;while(!go.load())std::this_thread::yield();x=FatFsBindExclusiveDrive(2,&c);});
        std::thread second([&]{++ready;while(!go.load())std::this_thread::yield();y=FatFsBindDrive(3,&c);});
        while(ready.load()!=2)std::this_thread::yield();
        go=true;first.join();second.join();
        assert(x!=y);_exit(0);
    }
    childStatus=0;assert(waitpid(mixedChild,&childStatus,0)==mixedChild && WIFEXITED(childStatus) && !WEXITSTATUS(childStatus));
    assert(FatFsBindExclusiveDrive(2,&c));
    assert(!FatFsBindDrive(2,&c) && !FatFsBindDrive(2,&a) && !FatFsBindDrive(3,&c));
    assert(!FatFsBindExclusiveDrive(3,&c));
    FatFsReleaseDrive(2);assert(!FatFsBindDrive(3,&c));
    assert(!FatFsAcquireDrive(2,&ro) && !FatFsAcquireExclusiveDrive(2,&a,&ro));
    readOnly=true; // the capability was pinned when the exclusive slot bound
    assert(FatFsAcquireExclusiveDrive(2,&c,&ro) && !ro);
    FatFsReleaseDrive(2);assert(!FatFsAcquireExclusiveDrive(2,&c,&ro));
    barrier=true;
    unsigned before=writes;
    assert(disk_write(0,reinterpret_cast<BYTE*>(data),0,1)==RES_ERROR && writes==before);
    assert(std::strstr(diagnosticLine,"pdrv=0 tid=0 pid=0 reason=shutdown-barrier"));
    barrier=false;
    assert(FatFsFlushDrive(0)==-5);
    failWrite=true;assert(disk_write(2,reinterpret_cast<BYTE*>(data),0,1)==RES_ERROR);failWrite=false;
    assert(std::strstr(diagnosticLine,"pdrv=2 tid=0 pid=0 reason=device-error"));
    assert(FatFsFlushDrive(2)==-5 && !FatFsBindDrive(2,&c) &&
           !FatFsBindExclusiveDrive(2,&c) && FatFsFlushDrive(2)==-5);
    readOnly=false;
    Device control{reinterpret_cast<DeviceOps*>(&ops),"control",DeviceType::Block,&ops};
    Device candidate{reinterpret_cast<DeviceOps*>(&ops),"candidate",DeviceType::Block,&ops};
    Device leased{reinterpret_cast<DeviceOps*>(&ops),"leased",DeviceType::Block,&ops};
    assert(FatFsBindDrive(6,&control) && FatFsBindDrive(7,&candidate) && FatFsBindDrive(8,&leased));
    lease=true;assert(disk_write(8,reinterpret_cast<BYTE*>(data),0,1)==RES_ERROR);lease=false;
    assert(std::strstr(diagnosticLine,"reason=extent-lease") && std::strstr(diagnosticLine,"path=/VOLATILE.DAT"));
    assert(KLogInit());
    logger.pid=51;logger.tgid=50;
    auto lateLog=[] {
        current=&logger;
        KLog("late kernel log from another thread");
        KLogCat(LogCat::General,LogLevel::Info,"late categorized kernel log");
        KLogSync();
    };
    // Control: the old ordering lets a late writer enter the logger while
    // its sector write is refused by the closed shutdown barrier.
    barrier=true;
    std::thread controlWriter(lateLog);controlWriter.join();
    assert(FatFsFlushDrive(6)==-5);
    assert(std::strstr(diagnosticLine,"pdrv=6 tid=51 pid=50 reason=shutdown-barrier"));
    barrier=false;logDrive=7;
    KLog("before stopping file log writes");
    const unsigned attempts=logAttempts, ring=ringEntries;
    KLogStopFileWrites();
    barrier=true;
    std::thread candidateWriter(lateLog);candidateWriter.join();
    assert(logAttempts==attempts && ringEntries==ring+2 && FatFsFlushDrive(7)==0);

}
