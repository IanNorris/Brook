#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <vector>
#include "GoldenWriter.h"
#include "acpi_tables.h"

namespace brook::acpi_tables_corpus {
using golden::Record;
using Bytes = std::vector<uint8_t>;
constexpr uint64_t Seed = 0x42524b4143504931;
constexpr uint64_t Rsdp = 0x100, Xsdt = 0x1000, Rsdt = 0x20000,
                   Fadt = 0x40000, Madt = 0x200000, Dsdt = 0x300000, Facs = 0x400000;
enum Operation : uint8_t {
    Init, Copy, Header, ValidTable, RootEntry, Find, DsdtLookup, CopyTable,
    Reset, PmTimer, SleepControls, LegacyPower, Normalize, S5Available, OperationCount
};
enum Layout : uint8_t {
    Normal, Legacy, RsdtFallback, BadRsdp, ShortRsdp, BadRoot, ShortRoot,
    BadFadt, ShortFadt, BadMadt, BadDsdt, Extended, Reduced, InvalidGas,
    BadControlLength, NoSci, DisagreeFacs, RootLimit, RootTooLong,
    TableLimit, TableTooLong, RsdpLimit, RsdpTooLong, RsdtLimit, FadtSized, DuplicateRoot, LayoutCount
};
struct Case {
    Operation op = Init;
    Layout layout = Normal;
    uint32_t index = 0, offset = 0, length = 16, fault = 0;
    bool shortRead = false, absent = false;
    uint8_t mutationRegion = 0, xorByte = 0;
    uint32_t mutationOffset = 0;
    bool repairChecksum = false;
};
inline Record Inputs(const Case& c) {
    return Record().U8(c.op).U8(c.layout).U32(c.index).U32(c.offset).U32(c.length)
        .U32(c.fault).Bool(c.shortRead).Bool(c.absent).U8(c.mutationRegion)
        .U8(c.xorByte).U32(c.mutationOffset).Bool(c.repairChecksum);
}
inline void Put(Bytes& bytes, size_t offset, uint64_t value, unsigned size) {
    for (unsigned i=0; i<size; ++i) bytes.at(offset+i)=uint8_t(value>>(i*8));
}
inline void Checksum(Bytes& bytes, size_t size, size_t offset) {
    bytes.at(offset)=0;
    uint8_t sum=0;
    for(size_t i=0;i<size;++i) sum+=bytes.at(i);
    bytes.at(offset)=uint8_t(0-sum);
}
inline Bytes Table(const char* signature, uint32_t size) {
    Bytes bytes(size);
    std::memcpy(bytes.data(),signature,4);
    Put(bytes,4,size,4);
    bytes[8]=6;
    Checksum(bytes,size,9);
    return bytes;
}
struct Region { uint64_t start; Bytes bytes; };
struct Firmware {
    const Case& input;
    Record trace;
    uint32_t calls=0;
    std::array<Region,6> regions;
    Firmware(const Case& c):input(c),trace(Inputs(c)),regions{{
        {Rsdp,Bytes(36)},{Xsdt,Table("XSDT",52)},{Rsdt,Table("RSDT",44)},
        {Fadt,Table("FACP",276)},{Madt,Table("APIC",64)},{Dsdt,Table("DSDT",48)}
    }} {
        auto& r=regions[0].bytes;
        auto& x=regions[1].bytes;
        auto& t=regions[2].bytes;
        auto& f=regions[3].bytes;
        auto& m=regions[4].bytes;
        auto& d=regions[5].bytes;
        std::memcpy(r.data(),"RSD PTR ",8); r[15]=2;
        Put(r,16,Rsdt,4); Put(r,20,36,4); Put(r,24,Xsdt,8);
        if(c.layout==Legacy) r[15]=0;
        if(c.layout==RsdtFallback || c.layout==RsdpLimit || c.layout==RsdpTooLong || c.layout==RsdtLimit) Put(r,24,0,8);
        Put(x,36,Fadt,8); Put(x,44,Madt,8);
        Put(t,36,Fadt,4); Put(t,40,Madt,4);
        Put(f,36,Facs,4); Put(f,40,Dsdt,4);
        Put(f,46,9,2); Put(f,48,0xb2,4); f[52]=0xd1;
        Put(f,64,0x404,4); Put(f,68,0x504,4); Put(f,76,0x408,4);
        f[89]=2; f[91]=4; Put(f,112,(1u<<10)|(1u<<8),4);
        f[116]=1; f[117]=8; f[119]=1; Put(f,120,0xcf9,8); f[128]=6;
        Put(m,36,0xfee00000,4); Put(m,40,1,4);
        m[44]=0; m[45]=8; m[46]=3; m[47]=2; Put(m,48,1,4);
        m[52]=4; m[53]=6; m[54]=1; m[55]=0xff; m[56]=0xff; m[57]=0xff;
        m[58]=1; m[59]=6;
        if(c.layout==Extended || c.layout==InvalidGas || c.layout==DisagreeFacs || c.layout==FadtSized) {
            Put(f,132,c.layout==DisagreeFacs?Facs+64:Facs,8);
            Put(f,140,Dsdt,8);
            for(auto field: {172u,184u,208u}) {
                f[field]=1; f[field+1]=field==208?32:16; f[field+3]=field==208?3:2;
                Put(f,field+4,field==172?0x404:field==184?0x504:0x408,8);
            }
            if(c.layout==InvalidGas) f[172]=0;
        }
        if(c.layout==Reduced) Put(f,112,1u<<20,4);
        if(c.layout==BadControlLength) f[89]=1;
        if(c.layout==NoSci) Put(f,46,0,2);
        if(c.layout==RootLimit || c.layout==RootTooLong) {
            x.resize(c.layout==RootLimit?AcpiTableReader::MaximumRootBytes-4:52);
            Put(x,4,c.layout==RootLimit?x.size():AcpiTableReader::MaximumRootBytes+4,4);
        }
        if(c.layout==TableLimit || c.layout==TableTooLong) {
            m.resize(c.layout==TableLimit?AcpiTableReader::MaximumTableBytes:64);
            Put(m,4,c.layout==TableLimit?m.size():AcpiTableReader::MaximumTableBytes+1,4);
        }
        if(c.layout==RsdpLimit || c.layout==RsdpTooLong) {
            if(c.layout==RsdpLimit)r.resize(4096);
            Put(r,20,c.layout==RsdpLimit?4096:4097,4);
        }
        if(c.layout==RsdtLimit) {
            t.resize(AcpiTableReader::MaximumRootBytes);
            Put(t,4,t.size(),4);
        }
        if(c.layout==FadtSized) {
            assert(c.offset>=36 && c.offset<=276);
            f.resize(c.offset);
            Put(f,4,f.size(),4);
        }
        if(c.layout==DuplicateRoot) {
            x.resize(60);
            Put(x,4,x.size(),4);
            Put(x,52,Fadt,8);
        }
        Checksum(r,20,8); Checksum(r,r.size(),32);
        for(auto& region:regions) if(region.start!=Rsdp) Checksum(region.bytes,region.bytes.size(),9);
        switch(c.layout) {
        case BadRsdp:r[8]^=1;break;
        case ShortRsdp:r.resize(20);break;
        case BadRoot:x[9]^=1;break;
        case ShortRoot:x.resize(36);break;
        case BadFadt:f[9]^=1;break;
        case ShortFadt:f.resize(115);break;
        case BadMadt:m[9]^=1;break;
        case BadDsdt:d[9]^=1;break;
        default:break;
        }
        if(c.xorByte && c.mutationRegion<regions.size()) {
            auto& region=regions[c.mutationRegion];
            if(c.mutationOffset<region.bytes.size()) {
                region.bytes[c.mutationOffset]^=c.xorByte;
                if(c.repairChecksum) {
                    if(region.start==Rsdp && region.bytes.size()>=36) {
                        Checksum(region.bytes,20,8); Checksum(region.bytes,36,32);
                    } else if(region.start!=Rsdp && region.bytes.size()>=36) {
                        Checksum(region.bytes,region.bytes.size(),9);
                    }
                }
            }
        }
    }
    static bool Read(void* context,uint64_t address,void* output,uint32_t length) {
        auto& self=*static_cast<Firmware*>(context);
        auto& trace=self.trace;
        trace.U64(address).U32(length);
        ++self.calls;
        for(const auto& region:self.regions) {
            if(address<region.start || address-region.start>region.bytes.size())continue;
            auto offset=address-region.start;
            if(length>region.bytes.size()-offset)continue;
            const bool failure=self.calls==self.input.fault;
            const uint32_t delivered=failure?(self.input.shortRead?length/2:0):length;
            if(delivered) std::memcpy(output,region.bytes.data()+offset,delivered);
            trace.Bool(!failure).U32(delivered);
            for(uint32_t i=0;i<delivered;++i)trace.U8(region.bytes[offset+i]);
            return !failure;
        }
        trace.Bool(false).U32(0);
        return false;
    }
};
inline void HeaderRecord(Record& trace,const AcpiSdtHeader& h) {
    const auto* p=reinterpret_cast<const uint8_t*>(&h);
    for(size_t i=0;i<sizeof(h);++i) trace.U8(p[i]);
}
inline void ReasonRecord(Record& trace,const char* reason) {
    if(!reason){trace.U32(0);return;}
    trace.U32(uint32_t(std::strlen(reason)+1));
    for(;*reason;++reason)trace.U8(uint8_t(*reason));
    trace.U8(0);
}
struct Original {
    using Reader=AcpiTableReader;
    static bool Normalize(uint8_t* data,uint32_t n){return AcpiDellNormalizeMadt(data,n);}
    static bool Available(AcpiS5Info value){return value.Available();}
};
template<class Implementation>
Record Run(const Case& c,uint32_t* calls=nullptr) {
    Firmware firmware(c);
    auto& trace=firmware.trace;
    typename Implementation::Reader reader;
    bool initialized=reader.Init(Firmware::Read,&firmware,Rsdp);
    trace.Bool(initialized).Bool(reader.Initialized()).U32(reader.RootEntryCount());
    AcpiSdtHeader header;
    std::memset(&header,0xa5,sizeof(header));
    auto* maybeHeader=c.absent?nullptr:&header;
    const uint64_t address=c.index==0?Fadt:c.index==1?Madt:c.index==2?Dsdt:0;
    const char* signature=c.index==0?"FACP":c.index==1?"APIC":c.index==2?"DSDT":"SSDT";
    Bytes output(std::min(c.length,AcpiTableReader::MaximumTableBytes)+1,0xa5);
    switch(c.op) {
    case Init:break;
    case Copy:trace.Bool(reader.Copy(address,c.absent?nullptr:output.data(),c.length));break;
    case Header:trace.Bool(reader.Header(address,header));break;
    case ValidTable:trace.Bool(reader.ValidTable(address,header));break;
    case RootEntry:trace.U64(reader.RootEntry(c.index,maybeHeader));break;
    case Find:trace.U64(reader.Find(c.absent?nullptr:signature,maybeHeader));break;
    case DsdtLookup:trace.U64(reader.Dsdt(maybeHeader));break;
    case CopyTable:trace.Bool(reader.CopyTable(address,c.offset,c.absent?nullptr:output.data(),c.length));break;
    case Reset:{auto v=reader.Reset();trace.Bool(v.available).U32(v.port).U8(v.value);ReasonRecord(trace,v.reason);break;}
    case PmTimer:{auto v=reader.PmTimer();trace.Bool(v.available).U32(v.port).Bool(v.wide);break;}
    case SleepControls:{const char* reason="unchanged";auto v=reader.SleepControls(c.absent?nullptr:&reason);trace.U32(v.pm1a).U32(v.pm1b);ReasonRecord(trace,reason);break;}
    case LegacyPower:{auto v=reader.LegacyPower();trace.U64(v.facs).U32(v.sci).U32(v.pm1aControl).U32(v.pm1bControl).U32(v.smiCommand).U8(v.acpiEnable);break;}
    case Normalize:{auto& data=firmware.regions[4].bytes;const uint32_t n=std::min<uint32_t>(c.length,data.size());trace.Bool(Implementation::Normalize(data.data(),n));for(auto b:data)trace.U8(b);break;}
    case S5Available:{AcpiS5Info value;value.controls.pm1a=uint16_t(c.index);trace.Bool(Implementation::Available(value));break;}
    default:std::abort();
    }
    HeaderRecord(trace,header);
    for(auto b:output)trace.U8(b);
    if(calls)*calls=firmware.calls;
    return trace;
}
template<class Visit>
void Fixtures(Visit visit) {
    for(unsigned layout=Normal;layout<RootLimit;++layout)
        for(unsigned op=Init;op<OperationCount;++op) {
            if(op==Normalize || op==S5Available)continue;
            for(unsigned index=0;index<3;++index)
                visit(Case{Operation(op),Layout(layout),index});
        }
    for(auto op:{Init,Copy,Header,ValidTable,RootEntry,Find,DsdtLookup,CopyTable,Reset,PmTimer,SleepControls,LegacyPower}) {
        for(auto layout:{Normal,Legacy,Extended}) {
            Case c{op,layout};
            uint32_t calls=0;
            Run<Original>(c,&calls);
            for(c.fault=1;c.fault<=calls;++c.fault) {
                c.shortRead=false;visit(c);c.shortRead=true;visit(c);
            }
        }
    }
    for(auto op:{Copy,CopyTable,RootEntry,Find,DsdtLookup,SleepControls}) {
        Case c{op,Normal};c.absent=true;visit(c);
    }
    for(auto n:{0u,1u,35u,36u,43u,44u,45u,46u,52u,58u,63u,64u,65u}) {
        Case c{Normalize,Normal};c.length=n;visit(c);
        c.op=CopyTable;c.offset=270;visit(c);
    }
    for(auto index:{0u,1u,2u,0xffffffffu}) {
        visit(Case{RootEntry,Normal,index});
        visit(Case{S5Available,Normal,index});
    }
    for(auto layout:{RootLimit,RootTooLong,RsdpLimit,RsdpTooLong,RsdtLimit})visit(Case{Init,layout});
    visit(Case{RootEntry,DuplicateRoot,2});
    for(auto op:{DsdtLookup,Reset,PmTimer,SleepControls,LegacyPower}) {
        for(auto length:{36u,43u,44u,115u,116u,128u,129u,139u,140u,147u,148u,183u,184u,195u,196u,219u,220u}) {
            Case c{op,FadtSized};c.offset=length;visit(c);
        }
    }
    for(auto layout:{TableLimit,TableTooLong})visit(Case{ValidTable,layout,1});
    for(unsigned region=0;region<6;++region) {
        for(auto offset:{0u,4u,8u,9u,15u,20u,24u,35u,36u,40u,44u,45u,46u,64u,89u,112u,132u,140u,172u,208u}) {
            Case c{Operation(region==4?Normalize:region==3?LegacyPower:region==5?DsdtLookup:Init),Normal};
            c.mutationRegion=uint8_t(region);c.mutationOffset=offset;c.xorByte=0x80;
            c.length=64;visit(c);c.repairChecksum=true;visit(c);
        }
    }
}
} // namespace brook::acpi_tables_corpus
