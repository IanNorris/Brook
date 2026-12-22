#include "gpt.h"
#include "device_storage_policy.h"
#include "usb_system_layout.h"
#include "usb_system.h"
#include "usb_system_fsck_policy.h"
#include "usb_system_pairing.h"
#include "usb_write_windows.h"

#include <cassert>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <utility>

using namespace brook;

namespace {
constexpr char good[]=
    "BRKUSB1\n532233445566778899aabbccddeeff00\n"
    "2752512,268435456\nc1002233445566778899aabbccddeeff\n";

void Store64(uint8_t* out,uint64_t value) {
    for(unsigned i=0;i<8;++i)out[i]=value>>(i*8);
}

void Store32(uint8_t* out,uint32_t value) {
    for(unsigned i=0;i<4;++i)out[i]=value>>(i*8);
}

struct ScanDisk {
    static constexpr uint64_t Sectors=8192;
    uint8_t mbr[512]{},primary[512]{},backup[512]{},entries[512]{},backupEntries[512]{};
    uint64_t failOffset=~uint64_t{0};
    int failResult=-5;
    unsigned reads=0;
};
unsigned registeredAliases=0;
bool failScanAllocation=false;

void Entry(uint8_t* entry,const uint8_t (&type)[16],const uint8_t (&guid)[16],
           uint64_t first,uint64_t sectors,const char* name);

void RefreshCopies(ScanDisk& disk) {
    std::memcpy(disk.backupEntries,disk.entries,sizeof(disk.entries));
    const uint32_t crc=StrictCrc32(disk.entries,sizeof(disk.entries));
    for(auto* header:{disk.primary,disk.backup}) {
        Store32(header+88,crc);
        Store32(header+16,StrictCrc32(header,92,true));
    }
}

void MakeGpt(ScanDisk& disk,const uint8_t (&guid)[16],uint32_t index=1,
             uint64_t first=2048,uint64_t count=1024) {
    disk={};
    disk.mbr[510]=0x55;disk.mbr[511]=0xaa;
    disk.mbr[446+4]=0xee;Store32(disk.mbr+446+8,1);Store32(disk.mbr+446+12,ScanDisk::Sectors-1);
    auto header=[&](uint8_t* h,bool backup) {
        std::memcpy(h,"EFI PART",8);
        Store32(h+8,0x10000);Store32(h+12,92);
        Store64(h+24,backup?ScanDisk::Sectors-1:1);
        Store64(h+32,backup?1:ScanDisk::Sectors-1);
        Store64(h+40,34);Store64(h+48,ScanDisk::Sectors-34);
        h[56]=1;
        Store64(h+72,backup?ScanDisk::Sectors-2:2);
        Store32(h+80,4);Store32(h+84,128);
    };
    header(disk.primary,false);header(disk.backup,true);
    const uint8_t type[16]={1};
    Entry(disk.entries+(index-1)*128,type,guid,first,count,"BROOKBOOT");
    RefreshCopies(disk);
}

void CheckTransportPolicy() {
    struct MockTransport {
        unsigned typed = 0, legacy = 0;
        bool supported = false, allow = false;
        UsbSystemTransport actual = UsbSystemTransport::Unknown;
    } state;
    static const DeviceOps ops{
        .read = nullptr, .write = nullptr,
        .ioctl = [](Device* disk, uint32_t op, void* value) {
            auto& mock = *static_cast<MockTransport*>(disk->priv);
            if (op == DEVICE_IOCTL_USB_SYSTEM_TRANSPORT) {
                assert(!value);
                ++mock.legacy;
                return 0;
            }
            assert(op == DEVICE_IOCTL_USB_SYSTEM_TRANSPORT_POLICY && value);
            ++mock.typed;
            if (!mock.supported) return -95;
            auto& request = *static_cast<UsbSystemTransportPolicy*>(value);
            assert(request.version == 1 && request.observed == UsbSystemTransport::Unknown);
            mock.allow = request.allowUas;
            request.observed = mock.actual;
            return mock.actual == UsbSystemTransport::Uas ? 0 : -95;
        },
        .close = nullptr,
    };
    Device disk{};
    disk.priv = &state;
    disk.ops = &ops;
    UsbSystemTransportPolicy policy{};
    assert(!UsbSystemSelectTransport(&disk, false, policy));
    assert(state.legacy == 1 && state.typed == 1 && policy.observed == UsbSystemTransport::Unknown);
    assert(UsbSystemSelectTransport(&disk, true, policy) == -95);
    policy.allowUas = true;
    assert(UsbSystemSelectTransport(&disk, true, policy) == -95);
    assert(state.legacy == 1 && state.typed == 3 && policy.observed == UsbSystemTransport::Unknown);
    state.supported = true;
    state.actual = UsbSystemTransport::Bot;
    assert(UsbSystemSelectTransport(&disk, true, policy) == -95 && state.allow);
    assert(policy.observed == UsbSystemTransport::Bot && state.legacy == 1);
    policy = {};
    assert(UsbSystemSelectTransport(&disk, false, policy) == -95 && !state.allow);
    assert(policy.observed == UsbSystemTransport::Bot && state.legacy == 1);
    policy = {};
    policy.allowUas = true;
    state.actual = UsbSystemTransport::Uas;
    assert(!UsbSystemSelectTransport(&disk, true, policy) && state.allow);
    assert(policy.observed == UsbSystemTransport::Uas && state.legacy == 1);
}

void CheckPairingBacking() {
    struct Fence {
        int result = 0;
        unsigned calls = 0;
    } fence;
    static const DeviceOps ops{
        .read = nullptr, .write = nullptr,
        .ioctl = [](Device* disk, uint32_t operation, void* arg) {
            assert(operation == DEVICE_IOCTL_WRITE_FENCED && !arg);
            auto& state = *static_cast<Fence*>(disk->priv);
            ++state.calls;
            return state.result;
        },
        .close = nullptr,
    };
    Device parent{};
    parent.ops = &ops;
    parent.priv = &fence;
    UsbSystemPairingBacking pending;
    assert(!pending.Available(true, true, true, false, false));
    assert(!fence.calls);

    UsbSystemPairingBacking checked;
    checked.PublishChecked(&parent,0);
    assert(!checked.Available(true, true, true, false, false));
    checked.PublishChecked(&parent,161);
    assert(checked.MatchesMount(161));
    assert(!checked.MatchesMount(162));
    assert(!checked.MatchesMount(0));
    assert(!checked.Available(false, true, true, false, false));
    assert(!checked.Available(true, false, true, false, false));
    assert(!checked.Available(true, true, false, false, false));
    assert(!checked.Available(true, true, true, true, false));
    assert(!checked.Available(true, true, true, false, true));
    assert(!fence.calls);
    assert(checked.Available(true, true, true, false, false));
    fence.result = 1;
    assert(!checked.Available(true, true, true, false, false));
    fence.result = -95;
    assert(!checked.Available(true, true, true, false, false));
    assert(fence.calls == 3);
}

void CheckBootScan() {
    static const BlockDeviceOps ops{
        .read=[](Device* d,uint64_t offset,void* buf,uint64_t len) {
            auto& disk=*static_cast<ScanDisk*>(d->priv);
            ++disk.reads;
            const uint8_t* data=nullptr;
            if(offset==0)data=disk.mbr;
            else if(offset==512)data=disk.primary;
            else if(offset==1024)data=disk.entries;
            else if(offset==(ScanDisk::Sectors-1)*512)data=disk.backup;
            else if(offset==(ScanDisk::Sectors-2)*512)data=disk.backupEntries;
            assert(data && len==512);
            if(offset==disk.failOffset) {
                if(disk.failResult>0)std::memcpy(buf,data,disk.failResult);
                return disk.failResult;
            }
            std::memcpy(buf,data,len);
            return int(len);
        },
        .write=[](Device*,uint64_t,const void*,uint64_t)->int {assert(false);return -30;},
        .ioctl=nullptr,.close=nullptr,
        .block_count=[](Device*)->uint64_t {return ScanDisk::Sectors;},
        .block_size=[](Device*)->uint32_t {return 512;},
    };
    const uint8_t guid[16]={2},foreign[16]={3},type[16]={1};
    GptBootIdentity identity{};
    std::memcpy(identity.guid,guid,16);
    identity.entry=1;identity.first=2048;identity.sectors=1024;
    ScanDisk decoy,selected;
    Device first{reinterpret_cast<const DeviceOps*>(&ops),"usb0",DeviceType::Block,&decoy};
    Device second{reinterpret_cast<const DeviceOps*>(&ops),"usb1",DeviceType::Block,&selected};
    Device* candidates[]={&first,&second};
    using Result=GptBootScanResult;
    GptBootMatch match{};
    auto scan=[&](Result expected) {
        const unsigned before=registeredAliases;
        assert(GptSelectManagedBoot(identity,candidates,2,match)==expected);
        assert(registeredAliases==before);
        if(expected==Result::Match)assert(match.parent==&second && !std::memcmp(match.entry+16,guid,16));
        else assert(!match.parent && StrictAllZero(match.entry,sizeof(match.entry)));
    };
    MakeGpt(decoy,foreign);MakeGpt(selected,guid);
    scan(Result::Match); // Same-label foreign disk enumerated before correct disk.
    assert(decoy.reads==5 && selected.reads==5);
    std::swap(candidates[0],candidates[1]);
    scan(Result::Match);
    std::swap(candidates[0],candidates[1]);

    // Entire foreign inventory must rule out the GUID, irrespective of label/extent.
    MakeGpt(decoy,guid);scan(Result::Ambiguous);
    MakeGpt(decoy,guid,2);scan(Result::Ambiguous);
    MakeGpt(decoy,guid,1,4096);scan(Result::Ambiguous);
    MakeGpt(decoy,foreign);
    MakeGpt(selected,guid,2);scan(Result::Missing);
    MakeGpt(selected,guid,1,4096);scan(Result::Missing);
    MakeGpt(selected,foreign);scan(Result::Missing);
    MakeGpt(selected,guid);

    // Validated ordinary MBR only, with both physical GPT header locations absent.
    decoy={};decoy.mbr[510]=0x55;decoy.mbr[511]=0xaa;
    decoy.mbr[446+4]=0x83;Store32(decoy.mbr+446+8,2048);Store32(decoy.mbr+446+12,1024);
    scan(Result::Match);
    std::memcpy(decoy.backup,"EFI PART",8);scan(Result::Indeterminate);
    decoy={};scan(Result::Indeterminate);
    MakeGpt(decoy,foreign);
    decoy.mbr[462+4]=0x83;Store32(decoy.mbr+462+8,2048);Store32(decoy.mbr+462+12,1024);
    scan(Result::Indeterminate); // Unsupported hybrid is never excluded by label.

    for(uint64_t offset:{uint64_t(0),uint64_t(512),uint64_t(1024),
                         (ScanDisk::Sectors-2)*512,(ScanDisk::Sectors-1)*512}) {
        MakeGpt(decoy,foreign);decoy.failOffset=offset;scan(Result::Indeterminate);
        decoy.failResult=511;scan(Result::Indeterminate);
        MakeGpt(decoy,foreign);
        MakeGpt(selected,guid);selected.failOffset=offset;scan(Result::Indeterminate);
        selected.failResult=511;scan(Result::Indeterminate);
        MakeGpt(selected,guid);
    }
    MakeGpt(decoy,foreign);decoy.backupEntries[127]^=1;scan(Result::Indeterminate);
    MakeGpt(decoy,foreign);decoy.primary[16]^=1;scan(Result::Indeterminate);
    MakeGpt(decoy,foreign);decoy.backup[16]^=1;scan(Result::Indeterminate);
    MakeGpt(decoy,foreign);MakeGpt(selected,guid);
    selected.entries[127]^=1;scan(Result::Indeterminate);
    MakeGpt(selected,guid);
    Entry(selected.entries+128,type,guid,4096,1024,"Duplicate");
    RefreshCopies(selected);scan(Result::Indeterminate);
    MakeGpt(selected,guid);
    Entry(selected.entries+128,type,foreign,2048,1024,"Overlap");
    RefreshCopies(selected);scan(Result::Indeterminate);
    MakeGpt(selected,guid);
    failScanAllocation=true;scan(Result::Indeterminate);failScanAllocation=false;

    const auto goodIdentity=identity;
    const unsigned priorReads=decoy.reads+selected.reads;
    identity.entry=2;scan(Result::Missing);
    identity=goodIdentity;identity.sectors=0;scan(Result::Missing);
    identity=goodIdentity;identity.first=~uint64_t{0};scan(Result::Missing);
    identity={};scan(Result::Missing);
    assert(decoy.reads+selected.reads==priorReads);
    identity=goodIdentity;scan(Result::Match);
    // Only the caller of a successful inventory may publish the selected P1.
    const unsigned before=registeredAliases;
    auto* partition=GptRegisterEntry(match.parent,identity.entry,match.entry);
    assert(partition && registeredAliases==before+1);
    assert(!std::strcmp(partition->name,"usb1p1") && PartitionParentDevice(partition)==&second);
    uint8_t actualGuid[16]{};uint32_t actualEntry=0;uint64_t actualFirst=0,actualSectors=0;
    assert(PartitionGptIdentity(partition,actualGuid,&actualEntry,&actualFirst,&actualSectors));
    assert(!std::memcmp(actualGuid,guid,16) && actualEntry==1 &&
           actualFirst==identity.first && actualSectors==identity.sectors);
}

void Entry(uint8_t* entry,const uint8_t (&type)[16],const uint8_t (&guid)[16],
           uint64_t first,uint64_t sectors,const char* name) {
    std::memcpy(entry,type,16);
    std::memcpy(entry+16,guid,16);
    Store64(entry+32,first);Store64(entry+40,first+sectors-1);
    for(unsigned i=0;name[i];++i)entry[56+i*2]=name[i];
}

void CheckLayout(const UsbSystemRecord& record) {
    const uint8_t bootType[16]={1},bootGuid[16]={2},wrongBoot[16]={3},backupGuid[16]={4};
    const uint8_t linuxType[]={0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};
    constexpr uint64_t first=2048;
    const uint64_t sectors=record.first-first;
    uint8_t entries[3*128]{};
    Entry(entries,bootType,bootGuid,first,sectors,"BROOKBOOT");
    Entry(entries+128,linuxType,record.guid,record.first,record.sectors,"BROOK_SYSTEM");
    Entry(entries+256,bootType,backupGuid,record.first+record.sectors,2048,"Backup");
    StrictGptHeader header{};
    header.count=3;header.entrySize=128;header.firstUsable=34;header.lastUsable=3907029134;
    auto validCopies=[&] {
        header.entriesCrc=StrictCrc32(entries,sizeof(entries));
        return StrictGptCheckCopies(header,entries,header,entries,sizeof(entries));
    };
    auto matches=[&](const uint8_t* guid,uint32_t index=1) {
        return UsbSystemEntriesMatch(header,entries,index,guid,first,sectors,record);
    };
    assert(validCopies()==StrictGptResult::Ok && matches(bootGuid));
    assert(!matches(wrongBoot)); // Same p2 on a different loader volume.
    assert(!matches(bootGuid,2));
    entries[128+56]='X';
    assert(!matches(bootGuid));
    entries[128+56]='B';
    entries[128+16]^=1;
    assert(!matches(bootGuid));
    entries[128+16]^=1;
    Store64(entries+128+40,record.first+record.sectors);
    assert(!matches(bootGuid));
    assert(validCopies()==StrictGptResult::OverlappingPartitions); // p3
    Store64(entries+128+40,record.first+record.sectors-1);
    Store64(entries+40,record.first);
    assert(validCopies()==StrictGptResult::OverlappingPartitions); // p1
}

void CheckWindows() {
    UsbWriteWindows windows;
    constexpr uint64_t bytes=16384;
    assert(!windows.Allows(512,1));
    assert(windows.CanOpenUpdate(false) && !windows.CanOpenUpdate(true));
    assert(!windows.Set(true,{512,513},bytes,512));
    assert(!windows.CanOpenUpdate(true));
    assert(!windows.Set(true,{bytes-512,1024},bytes,512));
    assert(windows.Set(true,{4096,8192},bytes,512));
    assert(windows.CanOpenUpdate(true));
    assert(!windows.Set(false,{3584,1024},bytes,512));
    assert(windows.Set(false,{512,3584},bytes,512));
    assert(!windows.Set(false,{12288,512},bytes,512));
    assert(windows.Allows(1024,1) && windows.Allows(1082+4096,2));
    assert(!windows.Allows(4095,2) && !windows.Allows(12287,2) && !windows.Allows(12288,1));
    assert(windows.Set(false,{},bytes,512));
    assert(!windows.Allows(1024,1) && windows.Allows(4096,512));
    assert(windows.Set(true,{},bytes,512));
    assert(!windows.Allows(4096,512));
    assert(windows.CanOpenUpdate(true));
    assert(!UsbWriteWindows{}.CanOpenUpdate(true)); // A different device remains ineligible.
    UsbWriteWindows noMount;            // no-mount boot: identified, system window never held
    noMount.identifiedBoot=true;
    assert(noMount.CanOpenUpdate(true) && !noMount.heldSystem);
    assert(noMount.Set(false,{512,3584},bytes,512) && noMount.Allows(1024,1) && !noMount.Allows(4096,512));
    // Removable-stick volume windows: never on the boot/system disk.
    assert(!noMount.OpenVolume({4096,4096},bytes,512));
    assert(!windows.OpenVolume({8192,4096},bytes,512));     // held the system window earlier
    UsbWriteWindows lexar;
    assert(lexar.SetEncrypted({8192,4096},bytes,512) && !lexar.OpenVolume({0,4096},bytes,512));
    UsbWriteWindows stick;
    assert(!stick.HasVolume() && !stick.Allows(1024,512));
    assert(!stick.OpenVolume({1000,4096},bytes,512));        // unaligned
    assert(!stick.OpenVolume({4096,bytes},bytes,512));       // past the end
    assert(!stick.OpenVolume({4096,0},bytes,512));
    assert(stick.OpenVolume({1024,2048},bytes,512) && stick.HasVolume());
    assert(stick.OpenVolume({1024,2048},bytes,512));         // same bounds: no-op
    assert(!stick.OpenVolume({2048,2048},bytes,512));        // overlap
    assert(stick.OpenVolume({4096,4096},bytes,512));
    assert(stick.Allows(1024,2048) && stick.Allows(4096,4096) && !stick.Allows(3072,1024) &&
           !stick.Allows(0,512) && !stick.Allows(2560,1024) && !stick.Allows(8192,512));
    // A stick never becomes a boot disk while a volume window is open.
    assert(!stick.CanOpenUpdate(false) && !stick.CanOpenUpdate(true));
    assert(!stick.Set(true,{12288,512},bytes,512) && !stick.Set(false,{12288,512},bytes,512));
    assert(!stick.SetEncrypted({12288,512},bytes,512));
    assert(!stick.CloseVolume({1024,1024}) && stick.CloseVolume({1024,2048}));
    assert(!stick.Allows(1024,512) && stick.Allows(4096,512) && stick.HasVolume());
    for(unsigned i=1;i<UsbWriteWindows::MaxVolumes;++i)
        assert(stick.OpenVolume({8192+512*i,512},bytes,512));
    assert(!stick.OpenVolume({1024,512},bytes,512));         // table full
    assert(stick.CloseVolume({4096,4096}));
    for(unsigned i=1;i<UsbWriteWindows::MaxVolumes;++i) assert(stick.CloseVolume({8192+512*i,512}));
    assert(!stick.HasVolume() && stick.CanOpenUpdate(false));
}

void CheckRecordBounds() {
    constexpr char guid[]="532233445566778899aabbccddeeff00";
    constexpr char uuid[]="c1002233445566778899aabbccddeeff";
    constexpr char zero[]="00000000000000000000000000000000";
    char text[128];
    UsbSystemRecord parsed{};
    auto parse=[&](const char* a,const char* extent,const char* b) {
        const int n=std::snprintf(text,sizeof(text),"BRKUSB1\n%s\n%s\n%s\n",a,extent,b);
        assert(n>0 && static_cast<unsigned>(n)<sizeof(text));
        return UsbSystemParse(text,n,parsed);
    };
    assert(parse(guid,"4294967288,8",uuid)); // Last sector fits READ(10).
    assert(parsed.first==4294967288ull && parsed.sectors==8);
    assert(!parse(guid,"4294967296,8",uuid));
    assert(!parse(guid,"8,4294967296",uuid));
    assert(!parse(guid,"4294967289,8",uuid));
    assert(!parse(guid,"0,8",uuid));
    assert(!parse(guid,"8,0",uuid));
    assert(!parse(zero,"8,8",uuid));
    assert(!parse(guid,"8,8",zero));
    assert(!parse("532233445566778899Aabbccddeeff00","8,8",uuid));
    assert(!parse(guid,"8,8","C1002233445566778899aabbccddeeff"));
}
}

namespace brook {
bool DeviceGenericStorageEnabled() { return false; }
bool DeviceGenericRemovable(const Device*) { return false; }
bool DeviceIsRegisteredGptAlias(Device*) { return false; }
bool DeviceRegisterGptAlias(Device* device, const DeviceGptAlias&) { return DeviceRegister(device); }

extern "C" bool DeviceRegister(Device*) {++registeredAliases;return true;}
extern "C" void* kmalloc(uint64_t bytes) {return failScanAllocation?nullptr:std::malloc(bytes);}
extern "C" void kfree(void* memory) {std::free(memory);}
extern "C" bool DeviceIsRegistered(Device*) {return true;}
extern "C" int DeviceWrite(Device*,uint64_t,const void*,uint64_t) {return -30;}
DeviceWriteResult DeviceWriteWithAdmission(Device* dev,uint64_t offset,const void* data,uint64_t length) {
    return {DeviceWrite(dev,offset,data,length),DeviceWriteAdmission::ExtentLease};
}
extern "C" int DeviceFlush(Device*) {return 0;}
extern "C" void KPrintf(const char*,...) {}
extern "C" void SerialPrintf(const char*,...) {}
}

void CheckFsckPolicy() {
    using A=UsbSystemFsckAction;
    assert(UsbSystemFsckClassify(true,0)==A::Continue);
    assert(UsbSystemFsckClassify(true,1)==A::Continue);
    assert(UsbSystemFsckClassify(true,2)==A::Reboot);
    assert(UsbSystemFsckClassify(true,3)==A::Reboot);
    const int refused[]={4,5,8,12,16,32,128,255,-1};
    for(int code:refused)assert(UsbSystemFsckClassify(true,code)==A::Refuse);
    assert(UsbSystemFsckClassify(false,0)==A::Refuse);  // killed by a signal
    uint8_t digest[32];
    for(unsigned i=0;i<32;++i) {
        auto nibble=[](char c){return uint8_t(c<='9'?c-'0':c-'a'+10);};
        digest[i]=uint8_t(nibble(UsbSystemFsckSha256[2*i])<<4|nibble(UsbSystemFsckSha256[2*i+1]));
    }
    assert(UsbSystemFsckDigestMatches(digest));
    for(unsigned i=0;i<32;++i) {
        digest[i]^=1;assert(!UsbSystemFsckDigestMatches(digest));digest[i]^=1;
    }
    UsbSystemFsckTranscript<8> transcript;
    transcript.Append("ab\x01\n",4);
    assert(transcript.length==4 && !std::strcmp(transcript.text,"ab?\n") && !transcript.truncated);
    transcript.Append("cdefg",5);
    assert(transcript.length==7 && transcript.truncated && !std::strcmp(transcript.text,"ab?\ncde"));
}

int main() {
    CheckTransportPolicy();
    CheckPairingBacking();
    CheckBootScan();
    CheckFsckPolicy();
    UsbSystemRecord record{};
    assert(UsbSystemParse(good,sizeof(good)-1,record));
    assert(record.first==2752512 && record.sectors==268435456);
    assert(record.guid[0]==0x53 && record.uuid[0]==0xc1);
    for(unsigned i=0;i<sizeof(good)-1;++i)assert(!UsbSystemParse(good,i,record));
    assert(!UsbSystemParse(good,sizeof(good),record));
    char bad[sizeof(good)];
    std::memcpy(bad,good,sizeof(bad));
    bad[8]='G';
    assert(!UsbSystemParse(bad,sizeof(bad)-1,record));
    std::memcpy(bad,good,sizeof(bad));
    bad[55]='7'; // Invalid sector alignment.
    assert(!UsbSystemParse(bad,sizeof(bad)-1,record));
    {
        // The grown BROOK_SYSTEM record: same GUID, start and fs UUID, 3759 groups.
        constexpr char grown[]=
            "BRKUSB1\n532233445566778899aabbccddeeff00\n"
            "2752512,985399296\nc1002233445566778899aabbccddeeff\n";
        UsbSystemRecord bigger{};
        assert(UsbSystemParse(grown,sizeof(grown)-1,bigger));
        assert(bigger.first==2752512 && bigger.sectors==985399296);
        assert(std::memcmp(bigger.guid,record.guid,16)==0 && std::memcmp(bigger.uuid,record.uuid,16)==0);
    }
    CheckRecordBounds();
    CheckLayout(record);
    CheckWindows();
}
