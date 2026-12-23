// Synthetic initialized inputs only. Compare existing pure policy and text helpers through the facade.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <array>
#include "rust_facade/VolumeProbe.h"

using namespace brook;
namespace rust=brook::rust_facade;
static unsigned failures=0;
#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed line %d: %s\n",__LINE__,#condition); ++failures; } } while (false)

static void Names() {
    for (unsigned fs=0;fs<=255;++fs) {
        const auto value=static_cast<VolumeFs>(fs);
        CHECK(std::strcmp(VolumeFsName(value),rust::VolumeFsName(value))==0);
        CHECK(VolumeFsIsFat(value)==rust::VolumeFsIsFat(value));
    }
    const char* labels[]={nullptr,"","MY STICK","a/b\\c",".hidden","  padded  ","tab\there","caf\xc3\xa9","\x7f\xff  ","   "};
    for (const char* label:labels) for (const unsigned capacity:{0u,1u,2u,8u,48u}) {
        char cpp[64],rs[64]; memset(cpp,0x5a,sizeof(cpp)); memset(rs,0x5a,sizeof(rs));
        VolumeMediaName(label,"fallback",cpp,capacity);
        rust::VolumeMediaName(label,"fallback",rs,capacity);
        CHECK(memcmp(cpp,rs,sizeof(cpp))==0);
    }
    const std::string longLabel=std::string(200,' ')+std::string(100,'x');
    char cpp[48],rs[48]; memset(cpp,0x5a,sizeof(cpp)); memset(rs,0x5a,sizeof(rs));
    VolumeMediaName(longLabel.c_str(),nullptr,cpp,sizeof(cpp));
    rust::VolumeMediaName(longLabel.c_str(),nullptr,rs,sizeof(rs));
    CHECK(memcmp(cpp,rs,sizeof(cpp))==0);
    for (const unsigned capacity:{8u,48u}) for (const unsigned stop:{0u,1u,8u,9u,98u,99u}) {
        memset(cpp,0x5a,sizeof(cpp)); memset(rs,0x5a,sizeof(rs));
        std::strcpy(cpp,"ABCDEFG"); std::strcpy(rs,"ABCDEFG");
        unsigned cppCalls=0,rsCalls=0;
        std::vector<std::string> cppTrace,rsTrace;
        const bool a=VolumeUniqueName(cpp,capacity,[&](const char* n){cppTrace.emplace_back(n);return cppCalls++<stop;});
        const bool b=rust::VolumeUniqueName(rs,capacity,[&](const char* n){rsTrace.emplace_back(n);return rsCalls++<stop;});
        CHECK(a==b && cppTrace==rsTrace && memcmp(cpp,rs,sizeof(cpp))==0);
    }
}

static void RootsAndLists() {
    uint8_t dir[128]{};
    for (const char* marker:{"BROOK   CFG","KERNEL     ","_ISO       ","VENTOY     ","MULTIBOOT  ","GRLDR      ","DATA       "}) {
        for (const uint8_t attr:{uint8_t(0x20),uint8_t(0x10),uint8_t(0x08),uint8_t(0x0f)}) {
            memset(dir,0,sizeof(dir));
            memcpy(dir,marker,11); dir[11]=attr;
            CHECK(VolumeFatRootHas(dir,sizeof(dir),marker)==rust::VolumeFatRootHas(dir,sizeof(dir),marker));
            CHECK(VolumeFatRootIsBrookBoot(dir,sizeof(dir))==rust::VolumeFatRootIsBrookBoot(dir,sizeof(dir)));
            CHECK(VolumeFatRootIsMultiboot(dir,sizeof(dir))==rust::VolumeFatRootIsMultiboot(dir,sizeof(dir)));
            for (unsigned capacity:{1u,2u,48u}) {
                char a[48],b[48]; memset(a,0x5a,sizeof(a)); memset(b,0x5a,sizeof(b));
                CHECK(VolumeFatRootLabel(dir,sizeof(dir),a,capacity)==rust::VolumeFatRootLabel(dir,sizeof(dir),b,capacity));
                CHECK(memcmp(a,b,sizeof(a))==0);
            }
            dir[0]=0xe5;
            CHECK(VolumeFatRootIsBrookBoot(dir,sizeof(dir))==rust::VolumeFatRootIsBrookBoot(dir,sizeof(dir)));
            CHECK(VolumeFatRootIsMultiboot(dir,sizeof(dir))==rust::VolumeFatRootIsMultiboot(dir,sizeof(dir)));
        }
    }
    for (const char* label:{(const char*)nullptr,"Ventoy","VTOYEFI","e2b","MULTIBOOT","Ventoy2","","STICK","ERB","eRb","erb","E2b","E3B"})
        CHECK(VolumeLabelIsMultiboot(label)==rust::VolumeLabelIsMultiboot(label));
    const char* lists[]={nullptr,"","# notes\n ABCD-1234 \r\n","*\n","abcd-1234 # comment\nXYZ\n","label:STICK\n"};
    for (const char* list:lists) for (const char* uuid:{(const char*)nullptr,"","ABCD-1234","abcd-1234","XYZ","STICK","ABCD-123"})
    {
        const uint32_t bytes=list?uint32_t(strlen(list)):0;
        CHECK(VolumeAllowlisted(list,bytes,uuid)==rust::VolumeAllowlisted(list,bytes,uuid));
        CHECK(VolumeOptedOut(list,bytes,uuid)==rust::VolumeOptedOut(list,bytes,uuid));
    }
    uint8_t header[512]{},entries[512]{};
    memcpy(header,"EFI PART",8); header[80]=4; header[84]=128;
    const uint8_t basic[16]={0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
    memcpy(entries+128,basic,16);
    for (uint32_t bytes:{0u,127u,128u,255u,256u,512u})
        CHECK(VolumeGptHasMicrosoftType(header,entries,bytes)==rust::VolumeGptHasMicrosoftType(header,entries,bytes));
    header[80]=1;
    CHECK(VolumeGptHasMicrosoftType(header,entries,512)==rust::VolumeGptHasMicrosoftType(header,entries,512));
    header[84]=127;
    CHECK(VolumeGptHasMicrosoftType(header,entries,512)==rust::VolumeGptHasMicrosoftType(header,entries,512));
}

// Every 3-byte label with each byte in 1..255, compared with the C++ matcher.
static void ThreeByteLabels() {
    unsigned multiboot=0;
    for (unsigned a=1;a<=255;++a) for (unsigned b=1;b<=255;++b) for (unsigned c=1;c<=255;++c) {
        const char label[4]={char(a),char(b),char(c),0};
        const bool cpp=VolumeLabelIsMultiboot(label),rs=rust::VolumeLabelIsMultiboot(label);
        CHECK(cpp==rs);
        multiboot+=cpp;
    }
    CHECK(multiboot>0);
    std::printf("three-byte labels: %u multi-boot\n",multiboot);
}

static void WritePolicy() {
    unsigned covered[9]{};
    for (unsigned fs=0;fs<=12;++fs) for (unsigned flags=0;flags<64;++flags) {
        VolumeWriteInput input{};
        input.fs=static_cast<VolumeFs>(fs);
        input.unsupported=(flags&1)?"unsupported fixture":nullptr;
        input.writeBlocked=(flags&2)?"blocked fixture":nullptr;
        input.allowlisted=flags&4; input.optedOut=flags&8; input.windowsDisk=flags&16; input.multibootDisk=flags&32;
        const auto cpp=VolumeDecideWrite(input),rs=rust::VolumeDecideWrite(input);
        CHECK(cpp.readWrite==rs.readWrite && strcmp(cpp.reason,rs.reason)==0);
        const auto raw=brook_rust_storage_volume_decide_write({uint8_t(fs),uint8_t(!!(flags&1)),uint8_t(!!(flags&2)),
            uint8_t(!!(flags&4)),uint8_t(!!(flags&8)),uint8_t(!!(flags&16)),uint8_t(!!(flags&32))});
        CHECK(unsigned(raw.reason)<9);
        if (unsigned(raw.reason)<9) ++covered[unsigned(raw.reason)];
    }
    for (unsigned i=0;i<9;++i) { CHECK(covered[i]>0); std::printf("write-decision outcome %u: %u cases\n",i,covered[i]); }
}

static void SealPlans() {
    const auto compare=[](const char* label,uint64_t disk,const VolumeExtent* extents,unsigned count) {
        const auto cpp=VolumePlanDiskSeal(disk,extents,count),rs=rust::VolumePlanDiskSeal(disk,extents,count);
        CHECK(cpp.valid==rs.valid && cpp.count==rs.count);
        for (unsigned i=0;i<VolumeSealPlan::MaxRanges;++i)
            CHECK(cpp.ranges[i].start==rs.ranges[i].start && cpp.ranges[i].length==rs.ranges[i].length);
        std::printf("seal-plan %s: valid=%u ranges=%u\n",label,unsigned(rs.valid),rs.count);
    };
    VolumeExtent one[]={{100,200}},whole[]={{0,1000}},adjacent[]={{0,10},{10,10},{500,500}};
    VolumeExtent overlap[]={{0,20},{10,10}},unsorted[]={{500,10},{100,10}},outside[]={{990,20}},past[]={{1001,1}},empty[]={{10,0}};
    compare("zero disk",0,nullptr,0); compare("none",1000,nullptr,0);
    compare("one",1000,one,1); compare("whole",1000,whole,1); compare("adjacent",1000,adjacent,3);
    compare("overlap",1000,overlap,2); compare("unsorted",1000,unsorted,2);
    compare("end exceeds disk",1000,outside,1); compare("start exceeds disk",1000,past,1); compare("zero extent",1000,empty,1);
    VolumeExtent many[17]; for (unsigned i=0;i<17;++i) many[i]={10+i*20ull,10};
    compare("exact range capacity",1000,many,15); compare("tail range capacity",1000,many,16); compare("interior range capacity",1000,many,17);
    VolumeExtent edge[]={{UINT64_MAX-10,10}};
    compare("maximum byte count",UINT64_MAX,edge,1);
}
int main() {
    Names(); RootsAndLists(); ThreeByteLabels(); WritePolicy(); SealPlans();
    if (failures) return 1;
    std::puts("test_volume_probe_boundary: OK");
    return 0;
}
