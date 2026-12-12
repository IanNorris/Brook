#include <atomic>
#include <cassert>
#include <cstdint>
#include <thread>
#include "device.h"
#include "block_write_leases.h"
#include "gpt.h"
#include <cstdarg>
namespace brook {
static bool retainAllowed=true;static unsigned retainedCount=0;
bool ModuleRetainAddresses(const uintptr_t* addresses,uint32_t count){retainedCount=count;for(unsigned i=0;i<count;++i)assert(addresses[i]);return retainAllowed;}
extern "C" void SerialPuts(const char*){}
extern "C" void SerialPrintf(const char*,...){}
struct Process;thread_local uintptr_t caller=1;Process* ProcessCurrent(){return reinterpret_cast<Process*>(caller);}}
namespace {
std::atomic<bool> entered=false,release=false,hold=false;
std::atomic<unsigned> writes=0;
int writeError=0;
int write(brook::Device*,uint64_t,const void*,uint64_t n) {
    ++writes;if(hold){entered=true;while(!release)std::this_thread::yield();}return writeError?writeError:int(n);
}
brook::BlockDeviceOps ops{nullptr,write,nullptr,nullptr,
    [](brook::Device*)->uint64_t{return 8;},[](brook::Device*)->uint32_t{return 512;}};
brook::Device dev{reinterpret_cast<brook::DeviceOps*>(&ops),"owned-fixture",brook::DeviceType::Block,nullptr};
}
int main() {
    using namespace brook;char data=0;
    assert(!DeviceFinalSyncOwner());
    BlockDeviceOps registeredOps{nullptr,write,[](Device* disk,uint32_t command,void* data) {
        assert(command==DEVICE_IOCTL_USB_UNMAP && data);
        ++*static_cast<unsigned*>(disk->priv);
        return 0;
    },nullptr,[](Device*)->uint64_t{return 1;},[](Device*)->uint32_t{return 512;}};
    Device fixture{reinterpret_cast<DeviceOps*>(&registeredOps),"module-storage",DeviceType::Block,nullptr};
    retainAllowed=false;assert(!DeviceRegister(&fixture) && !DeviceIsRegistered(&fixture) && retainedCount==4);
    retainAllowed=true;assert(DeviceRegister(&fixture) && DeviceIsRegistered(&fixture));assert(DeviceUnregister(&fixture));
    hold=true;std::thread writer([&]{caller=2;assert(DeviceWrite(&dev,0,&data,1)==1);});
    while(!entered)std::this_thread::yield();
    assert(!DeviceCloseWrites());release=true;writer.join();hold=false;
    assert(DeviceCloseWrites());
    assert(DeviceFinalSyncOwner());
    unsigned old=writes;std::thread late([&]{caller=2;assert(!DeviceFinalSyncOwner());for(int i=0;i<1000;++i) {
        const auto result=DeviceWriteWithAdmission(&dev,0,&data,1);
        assert(result.count==-30 && result.admission==DeviceWriteAdmission::ShutdownBarrier);
    }assert(!DeviceReopenWrites());});late.join();
    assert(writes==old);assert(DeviceWrite(&dev,0,&data,1)==1);assert(writes==old+1);
    assert(DeviceCloseWrites());assert(DeviceReopenWrites());assert(!DeviceFinalSyncOwner());assert(DeviceWrite(&dev,0,&data,1)==1);
    assert(DeviceWrite(nullptr,0,&data,1)==-19);
    // Nested partition calls are independently admitted. Their outer call
    // keeps closure from overtaking an in-progress nested write.
    DeviceOps partitionOps{nullptr,[](Device*,uint64_t offset,const void* p,uint64_t n){return DeviceWrite(&dev,offset,p,n);},nullptr,nullptr};
    Device partition{&partitionOps,"partition-fixture",DeviceType::Block,nullptr};
    assert(DeviceWrite(&partition,0,&data,1)==1);assert(DeviceCloseWrites());assert(DeviceWrite(&partition,0,&data,1)==1);assert(DeviceReopenWrites());
    // The private ESP interval fences other callers, including a partition
    // alias, while unrelated writes on the same disk can proceed.
    assert(!DeviceReservePrivateBootWrite(&dev, {512, 512}));
    assert(DeviceRegister(&dev));
    hold=true;entered=false;release=false;
    std::thread preceding([&]{caller=2;assert(DeviceWrite(&partition,512,&data,1)==1);});
    while (!entered) std::this_thread::yield();
    assert(!DeviceReservePrivateBootWrite(&dev, {512, 512}));
    release=true;preceding.join();hold=false;
    assert(!DeviceReservePrivateBootWrite(&dev, {~uint64_t{0}-1, 2}));
    assert(DeviceReservePrivateBootWrite(&dev, {512, 512}));
    assert(!DeviceReservePrivateBootWrite(&dev, {512, 512}));
    assert(!DeviceCloseWrites());
    assert(DeviceWrite(&partition,512,&data,1)==1);
    assert(DeviceWrite(&dev,1023,&data,2)==-30);
    std::thread outside([&]{caller=2;
        assert(DeviceWrite(&partition,512,&data,1)==-30);
        assert(DeviceWrite(&dev,511,&data,2)==-30);
        assert(DeviceWrite(&dev,1024,&data,1)==1);
        assert(!DeviceReleasePrivateBootWrite(&dev, true));
    });
    outside.join();
    assert(!DeviceReleasePrivateBootWrite(&partition, true));
    assert(DeviceReleasePrivateBootWrite(&dev, true));
    assert(DeviceWrite(&partition,512,&data,1)==1);
    // Exercise the production GPT/MBR sub-device handler with a lease at the
    // translated parent offset. It must preserve the type of the rejection.
    const BlockDeviceOps tableOps{[](Device*,uint64_t at,void* dst,uint64_t length) {
        assert(!at && length==512);
        auto* sector=static_cast<uint8_t*>(dst);
        for(unsigned i=0;i<512;++i)sector[i]=0;
        sector[450]=0x0c;sector[454]=1;sector[458]=2;sector[510]=0x55;sector[511]=0xaa;
        return 512;
    },write,nullptr,nullptr,ops.block_count,ops.block_size};
    Device table{reinterpret_cast<const DeviceOps*>(&tableOps),"admit",DeviceType::Block,nullptr};
    assert(DeviceRegister(&table) && MbrProbeDevice(&table)==1);
    auto* sub=DeviceFind("admitp1");
    assert(sub && PartitionParentDevice(sub)==&table);
    assert(DeviceReservePrivateBootWrite(&table,{512,1024}));
    old=writes;
    std::thread foreign([&] {
        caller=2;
        const auto admission=DeviceWriteWithAdmission(sub,0,&data,1);
        assert(admission.count==-30 && admission.admission==DeviceWriteAdmission::ExtentLease);
        assert(DeviceWrite(sub,0,&data,1)==-30);
    });
    foreign.join();
    assert(writes==old && DeviceWrite(sub,0,&data,1)==1);
    writeError=-30;
    auto driverError=DeviceWriteWithAdmission(sub,0,&data,1);
    assert(driverError.count==-30 && driverError.admission==DeviceWriteAdmission::Admitted);
    writeError=-5;
    driverError=DeviceWriteWithAdmission(sub,0,&data,1);
    assert(driverError.count==-5 && driverError.admission==DeviceWriteAdmission::Admitted);
    writeError=0;
    assert(DeviceReleasePrivateBootWrite(&table,true));
    Device parent{reinterpret_cast<DeviceOps*>(&registeredOps),"lease-parent",DeviceType::Block,nullptr};
    Device owner{reinterpret_cast<DeviceOps*>(&registeredOps),"lease-owner",DeviceType::Block,nullptr};
    assert(DeviceRegister(&parent));assert(DeviceRegister(&owner));
    const BlockWriteLease leases[]={{reinterpret_cast<uintptr_t>(&parent),0,0,100},
        {reinterpret_cast<uintptr_t>(&parent),reinterpret_cast<uintptr_t>(&owner),100,100}};
    hold=true;entered=false;release=false;
    std::thread pending([&]{caller=2;assert(DeviceWrite(&parent,300,&data,1)==1);});
    while(!entered)std::this_thread::yield();
    assert(!DeviceInstallBootWriteLeases(leases,2));
    release=true;pending.join();hold=false;
    assert(DeviceInstallBootWriteLeases(leases,2));
    assert(!DeviceReservePrivateBootWrite(&parent, {50, 10}));
    unsigned trims=0;
    parent.priv=&trims;
    DeviceWriteWindow ranges[]={{100,20},{150,50}};
    UsbUnmapBatch batch{ranges,2};
    assert(DeviceUsbUnmapLeased(&parent,&owner,batch)==0 && trims==1);
    assert(DeviceUsbUnmapLeased(&parent,&dev,batch)==-30 && trims==1);
    ranges[1]={199,2};
    assert(DeviceUsbUnmapLeased(&parent,&owner,batch)==-30 && trims==1);
    ranges[1]={0,20};
    assert(DeviceUsbUnmapLeased(&parent,&owner,batch)==-30 && trims==1);
    ranges[1]={150,50};
    assert(DeviceCloseWrites());
    std::thread lateTrim([&] {caller=2;assert(DeviceUsbUnmapLeased(&parent,&owner,batch)==-30);});
    lateTrim.join();
    assert(trims==1 && DeviceReopenWrites());
    assert(!DeviceUnregister(&parent));assert(!DeviceUnregister(&owner));
    assert(DeviceWrite(&parent,99,&data,1)==-30);
    const auto refused=DeviceWriteWithAdmission(&parent,100,&data,1);
    assert(refused.count==-30 && refused.admission==DeviceWriteAdmission::ExtentLease);
    assert(DeviceWrite(&parent,200,&data,1)==1);
    assert(DeviceWriteLeased(&parent,&owner,100,&data,1)==1);
    assert(DeviceWriteLeased(&parent,&owner,199,&data,2)==-30);
    assert(DeviceWriteLeased(&parent,&dev,100,&data,1)==-30);
    DeviceOps ownerOps{nullptr,[](Device* d,uint64_t at,const void* p,uint64_t n){
        return DeviceWriteLeased(static_cast<Device*>(d->priv),d,100+at,p,n);
    },nullptr,nullptr};
    DeviceOps aliasOps{nullptr,[](Device* d,uint64_t at,const void* p,uint64_t n){
        return DeviceWrite(static_cast<Device*>(d->priv),100+at,p,n);
    },nullptr,nullptr};
    owner.ops=&ownerOps;owner.priv=&parent;
    Device alias{&aliasOps,"lease-alias",DeviceType::Block,&parent};
    assert(DeviceWrite(&owner,0,&data,1)==1);
    assert(DeviceWrite(&alias,0,&data,1)==-30);
    assert(DeviceCloseWrites());
    std::thread blocked([&]{caller=2;assert(DeviceWriteLeased(&parent,&owner,100,&data,1)==-30);});blocked.join();
    assert(DeviceWriteLeased(&parent,&owner,100,&data,1)==1);assert(DeviceReopenWrites());
    assert(!DeviceReservePrivateBootWrite(&parent, {512, 512}, true));
    assert(DeviceCloseWrites());
    assert(!DeviceReservePrivateBootWrite(&parent, {512, 512}));
    std::thread wrongOwner([&] {
        caller=2;
        assert(!DeviceReservePrivateBootWrite(&parent, {512, 512}, true));
    });
    wrongOwner.join();
    assert(DeviceReservePrivateBootWrite(&parent, {512, 512}, true));
    assert(DeviceWrite(&parent,512,&data,1)==1);
    assert(DeviceReleasePrivateBootWrite(&parent, true));
    assert(DeviceReopenWrites());
    assert(DeviceReservePrivateBootWrite(&dev, {512, 512}));
    assert(!DeviceUnregister(&dev));
    assert(DeviceReleasePrivateBootWrite(&dev, false));
    assert(DeviceWrite(&dev,512,&data,1)==-30);
    assert(!DeviceReservePrivateBootWrite(&dev, {512, 512}));
    assert(DeviceCloseWrites());
    assert(DeviceWrite(&dev,512,&data,1)==-30);
    assert(DeviceWrite(&dev,1024,&data,1)==1);
    assert(DeviceReopenWrites());
    // Read-only seals (NTFS): a sealed partition refuses writes through
    // itself and through its parent disk at the translated offset, until reboot.
    old=writes;
    assert(!DeviceSealReadOnly(nullptr) && !DeviceSealedReadOnly(sub));
    assert(DeviceSealReadOnly(sub) && DeviceSealedReadOnly(sub) && !DeviceSealedReadOnly(&table));
    const auto sealed=DeviceWriteWithAdmission(sub,0,&data,1);
    assert(sealed.count==-30 && sealed.admission==DeviceWriteAdmission::ExtentLease);
    assert(DeviceWrite(sub,1023,&data,1)==-30);
    assert(DeviceWrite(&table,512,&data,1)==-30 && DeviceWrite(&table,1535,&data,1)==-30);
    assert(DeviceWrite(&table,0,&data,1000)==-30);
    assert(writes==old);
    assert(DeviceWrite(&table,0,&data,1)==1 && DeviceWrite(&table,1536,&data,1)==1 && writes==old+2);
    assert(DeviceSealReadOnly(sub)); // idempotent, still sealed
    assert(DeviceCloseWrites() && DeviceReopenWrites() && DeviceWrite(sub,0,&data,1)==-30);
}
