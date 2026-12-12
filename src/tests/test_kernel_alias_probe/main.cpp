#include "../../kernel/src/memory/kernel_alias_probe.h"
#include "../../kernel/src/hda_dell_tone_ram.h"
#include <cassert>
#include <cstdint>
using namespace brook;
struct Tables {
    uint64_t data[4][512]{};unsigned reads=0;
    uint64_t base=0x1000;
    bool readEntry(uint64_t page,uint16_t index,uint64_t& out){
        ++reads;if(page<base || page-base>=sizeof(data) || (page&4095) || index>=512)return false;
        out=data[(page-base)/4096][index];return true;
    }
};
int main(){
    Tables t;KernelAliasMapping out{};constexpr uint64_t va=0x12345000;
    t.data[0][0]=0x2003;t.data[1][0]=0x3003;t.data[2][(va>>21)&511]=0x4003;
    const unsigned pt=(va>>12)&511;
    t.data[3][pt]=0x56789003;
    assert(InspectKernelAlias(t,0x1000,va,out) && out.writable && out.executable);
    t.data[1][0]|=1ull<<63;assert(InspectKernelAlias(t,0x1000,va,out) && !out.executable);t.data[1][0]&=~(1ull<<63);
    t.data[1][0]=0x3001;assert(InspectKernelAlias(t,0x1000,va,out) && out.present && !out.writable);
    t.data[1][0]=0x3003;t.data[3][pt]=0x56789001;
    assert(InspectKernelAlias(t,0x1000,va,out) && out.present && !out.writable);
    t.data[0][0]|=4;t.data[1][0]|=4;t.data[2][(va>>21)&511]|=4;t.data[3][pt]|=4;
    assert(InspectKernelAlias(t,0x1000,va,out) && out.user);
    t.data[1][0]&=~4ull;
    assert(InspectKernelAlias(t,0x1000,va,out) && !out.user);
    t.data[0][0]&=~4ull;t.data[2][(va>>21)&511]&=~4ull;
    t.data[3][pt]=0x56789003;
    for(unsigned pat=0;pat<8;++pat){
        uint64_t flags=3|uint64_t(pat&1)<<3|uint64_t((pat>>1)&1)<<4|uint64_t((pat>>2)&1)<<7;
        t.data[3][pt]=0x56789000|flags;
        assert(InspectKernelAlias(t,0x1000,va,out) && out.present && out.pageShift==12 && out.patIndex==pat && out.physical==0x56789000);
    }
    for(unsigned pat=0;pat<8;++pat){
        uint64_t flags=0x83|uint64_t(pat&1)<<3|uint64_t((pat>>1)&1)<<4|uint64_t((pat>>2)&1)<<12;
        t.data[2][(va>>21)&511]=0x40000000|flags;
        assert(InspectKernelAlias(t,0x1000,va,out) && out.present && out.pageShift==21 && out.patIndex==pat && out.physical==0x40000000+(va&0x1fffff));
        t.data[1][0]=0x80000000|flags;
        assert(InspectKernelAlias(t,0x1000,va,out) && out.present && out.pageShift==30 && out.patIndex==pat && out.physical==0x80000000+va);
        t.data[1][0]=0x3003;
    }
    t.data[0][256]=0x2003;t.data[2][(va>>21)&511]=0x4003;t.data[3][pt]=0x56789003;
    assert(InspectKernelAlias(t,0x1000,0xffff800012345000ull,out) && out.present && out.physical==0x56789000);
    // Audit the same mapping at both 4 KiB and 2 MiB granularity.
    t.data[2][(va>>21)&511]=(va&~uint64_t(0x1fffff))|0x83;
    assert(InspectKernelAlias(t,0x1000,0xffff800012345000ull,out) && out.pageShift==21 &&
           HdaDellToneRamMappingMatches(va,0xffff800012345000ull,0xffff800000000000ull,out));
    assert(!HdaDellToneRamMappingMatches(va+4096,0xffff800012345000ull,0xffff800000000000ull,out));
    t.data[2][(va>>21)&511]=0;assert(InspectKernelAlias(t,0x1000,va,out) && !out.present);
    t.data[2][(va>>21)&511]=0x40002083;assert(!InspectKernelAlias(t,0x1000,va,out));
    t.data[1][0]=0x5003;assert(!InspectKernelAlias(t,0x1000,va,out));
    t.data[1][0]=3;assert(!InspectKernelAlias(t,0x1000,va,out));
    t.data[0][0]=0x2083;assert(!InspectKernelAlias(t,0x1000,va,out));
    assert(!InspectKernelAlias(t,0x1001,va,out) && !InspectKernelAlias(t,kPhysicalSpan,va,out) &&
           !InspectKernelAlias(t,0x1000,0x0000800000000000ull,out));
    // A high physical root and a high next-level table are valid in the HHDM.
    t.base=64ull<<30;
    t.data[0][256]=(t.base+0x1000)|3;
    t.data[1][64]=t.base|0x83;
    assert(InspectKernelAlias(t,t.base,0xffff801000001000ull,out) &&
           out.present && out.pageShift==30 && out.physical==t.base+0x1000);
}
