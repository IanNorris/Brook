#pragma once
#include <stdint.h>
namespace brook {
// xHCI 1.22 §7.1: byte ownership write leaves the BIOS semaphore untouched.
// Preflight the entire bounded capability list before taking ownership.
inline constexpr uint32_t XhciLegacyOsOwned=1u<<24;
inline constexpr uint32_t XhciLegacyBiosOwned=1u<<16;
inline constexpr uint32_t XhciLegacySmiEnables=(1u<<0)|(1u<<4)|(7u<<13);

template<class Io> bool XhciFindLegacyCapability(Io& io,uint32_t first,uint32_t bytes,uint32_t& legacy) {
    legacy=0;if(bytes<8)return false;
    uint32_t offset=first;
    for(unsigned hops=0;offset && hops<256;++hops) {
        if((offset&3) || offset<0x20 || offset>bytes-4)return false;
        const uint32_t header=io.read(offset);
        if(header==0xffffffffu)return false;
        if((header&255)==1) {
            if(legacy || offset>bytes-8)return false;
            legacy=offset;
        }
        const uint32_t delta=((header>>8)&255)*4;
        if(!delta){offset=0;break;}
        if(delta>bytes-offset-4)return false;
        offset+=delta;
    }
    return !offset;
}

enum class XhciLegacyObservation : uint8_t { Invalid, Absent, NeedsOwnership, SmiEnabled, Ready };
struct XhciLegacySnapshot {
    uint32_t offset=0, ownership=0xffffffffu, control=0xffffffffu;
};

// Diagnostic comparison: never request ownership, acknowledge events or wait
// for firmware. Continue only when the existing hardware state is usable.
template<class Io> XhciLegacyObservation XhciObserveLegacyOwnership(Io& io,uint32_t first,uint32_t bytes,
                                                                   XhciLegacySnapshot& out) {
    out={};
    if(!XhciFindLegacyCapability(io,first,bytes,out.offset))return XhciLegacyObservation::Invalid;
    if(!out.offset)return XhciLegacyObservation::Absent;
    out.ownership=io.read(out.offset);
    out.control=io.read(out.offset+4);
    if((out.ownership&255)!=1 || out.control==0xffffffffu)return XhciLegacyObservation::Invalid;
    if((out.ownership&(XhciLegacyOsOwned|XhciLegacyBiosOwned))!=XhciLegacyOsOwned)
        return XhciLegacyObservation::NeedsOwnership;
    if(out.control&XhciLegacySmiEnables)return XhciLegacyObservation::SmiEnabled;
    return XhciLegacyObservation::Ready;
}

template<class Io> bool XhciAcquireFirmwareOwnership(Io& io,uint32_t first,uint32_t bytes,
                                                      uint32_t& legacy) {
    if(!XhciFindLegacyCapability(io,first,bytes,legacy))return false;
    if(!legacy)return true;
    io.writeByte(legacy+3,static_cast<uint8_t>((io.read(legacy)>>24)|1));
    bool acquired=false;
    for(unsigned tries=0;tries<1000000;++tries) {
        const auto state=io.read(legacy);
        if((state&(XhciLegacyOsOwned|XhciLegacyBiosOwned))==XhciLegacyOsOwned){acquired=true;break;}
        if(!io.wait())break;
    }
    if(!acquired)return false;
    // Preserve reserved fields; disable the five SMI enables and acknowledge
    // ownership/PCI/BAR W1C events. Do not write reserved-zero fields.
    constexpr uint32_t reserved=(7u<<1)|(255u<<5)|(7u<<17);
    io.write(legacy+4,(io.read(legacy+4)&reserved)|(7u<<29));
    return !(io.read(legacy+4)&XhciLegacySmiEnables);
}
}
