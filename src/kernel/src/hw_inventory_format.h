#pragma once
#include <stdint.h>

// Read-only hardware inventory formatting. Pure functions over caller-supplied
// readers so the exact output can be host-tested. Nothing here writes device
// registers: PCI BARs are decoded from their current values and never sized
// (sizing would require writing all-ones), VPD and MSI-X tables are not read,
// and ACPI table bodies other than MCFG/DMAR are never examined.
namespace brook {

namespace rust_facade { struct HwTextAccess; }

class HwText {
    char* buffer_;uint32_t capacity_;uint32_t length_=0;bool overflow_=false;
    // The Rust port (rust_facade/HwInventoryFormat.h) lends buffer_ to Rust and stores the new length_
    // and overflow_ back; this friend is its only access to the private state.
    friend struct rust_facade::HwTextAccess;
public:
    HwText(char* buffer,uint32_t capacity):buffer_(buffer),capacity_(capacity){if(capacity_)buffer_[0]=0;}
    // For a global whose buffer is already zero (static storage): constant-initialized, so
    // no static constructor runs, which the kernel never executes (check_kernel_init_array.py).
    struct BufferIsZeroed{};
    constexpr HwText(char* buffer,uint32_t capacity,BufferIsZeroed):buffer_(buffer),capacity_(capacity){}
    void ch(char c) {
        if(!capacity_ || length_+1>=capacity_){overflow_=true;return;}
        buffer_[length_++]=c;buffer_[length_]=0;
    }
    void str(const char* s){while(s && *s)ch(*s++);}
    // Printable ASCII only; anything else becomes '.'.
    void raw(const char* s,uint32_t n){for(uint32_t i=0;i<n;++i){const char c=s[i];ch(c>=32 && c<127?c:'.');}}
    void hex(uint64_t v,unsigned digits=0) {
        char d[16];unsigned n=0;
        do{const unsigned x=unsigned(v&15);d[n++]=char(x<10?'0'+x:'a'+x-10);v>>=4;}while(v && n<16);
        while(n<digits && n<16)d[n++]='0';
        while(n)ch(d[--n]);
    }
    void hx(uint64_t v,unsigned digits=0){str("0x");hex(v,digits);}
    void dec(uint64_t v){char d[20];unsigned n=0;do{d[n++]=char('0'+v%10);v/=10;}while(v);while(n)ch(d[--n]);}
    void size(uint64_t bytes) {
        const char* unit[]={"B","KB","MB","GB","TB"};unsigned u=0;
        while(u<4 && bytes>=1024 && !(bytes&1023)){bytes>>=10;++u;}
        dec(bytes);str(unit[u]);
    }
    void end(){ch('\n');}
    uint32_t length() const {return length_;}
    bool overflow() const {return overflow_;}
    const char* data() const {return buffer_;}
};

inline const char* HwPciClassName(uint8_t cls,uint8_t sub) {
    switch(cls) {
    case 0x01: return sub==0x06?"sata":sub==0x08?"nvme":sub==0x04?"raid":"storage";
    case 0x02: return "network";
    case 0x03: return sub==0x00?"vga":sub==0x02?"3d":"display";
    case 0x04: return sub==0x03?"hda-audio":"multimedia";
    case 0x05: return "memory";
    case 0x06: return sub==0x00?"host-bridge":sub==0x01?"isa-bridge":sub==0x04?"pci-bridge":"bridge";
    case 0x07: return "comm";
    case 0x08: return "system";
    case 0x0c: return sub==0x03?"usb":sub==0x05?"smbus":sub==0x80?"serial-bus":"serial";
    case 0x0d: return "wireless";
    case 0x10: return "crypto";
    case 0x11: return "signal";
    case 0x12: return "accel";
    case 0x13: return "instr";
    default: return "other";
    }
}

inline const char* HwPcieTypeName(unsigned type) {
    switch(type){case 0:return "endpoint";case 1:return "legacy-endpoint";case 4:return "root-port";
        case 5:return "upstream";case 6:return "downstream";case 7:return "pcie-to-pci";
        case 8:return "pci-to-pcie";case 9:return "rc-endpoint";case 10:return "rc-event";default:return "reserved";}
}

inline const char* HwExtCapName(unsigned id) {
    switch(id){case 0x01:return "aer";case 0x02:return "vc";case 0x03:return "dsn";case 0x04:return "power-budget";
        case 0x05:return "rclink";case 0x0b:return "vsec";case 0x0d:return "acs";case 0x0e:return "ari";
        case 0x0f:return "ats";case 0x10:return "sriov";case 0x13:return "page-request";case 0x15:return "rebar";
        case 0x16:return "dpa";case 0x17:return "tph";case 0x18:return "ltr";case 0x19:return "secondary-pcie";
        case 0x1b:return "pasid";case 0x1d:return "dpc";case 0x1e:return "l1ss";case 0x1f:return "ptm";
        case 0x23:return "dvsec";case 0x24:return "vf-rebar";case 0x25:return "dlf";case 0x26:return "phy-16gt";
        case 0x27:return "lane-margin";case 0x2a:return "phy-32gt";default:return "ext";}
}

inline const char* HwCapName(unsigned id) {
    switch(id){case 0x01:return "pm";case 0x03:return "vpd";case 0x05:return "msi";case 0x09:return "vendor";
        case 0x0a:return "debug";case 0x0d:return "ssvid";case 0x10:return "pcie";case 0x11:return "msix";
        case 0x12:return "sata";case 0x13:return "af";case 0x14:return "ea";default:return "cap";}
}

namespace hw_inventory_detail {

constexpr uint16_t PciVendorDeviceOffset = 0x00;
constexpr uint16_t PciCommandStatusOffset = 0x04;
constexpr uint16_t PciClassRevisionOffset = 0x08;
constexpr uint16_t PciHeaderTypeRegisterOffset = 0x0c;
constexpr uint16_t PciBarOffset = 0x10;
constexpr uint16_t PciCardBusCapabilityOffset = 0x14;
constexpr uint16_t PciBridgeBusNumbersOffset = 0x18;
constexpr uint16_t PciBridgeIoWindowOffset = 0x1c;
constexpr uint16_t PciBridgeMemoryWindowOffset = 0x20;
constexpr uint16_t PciBridgePrefetchWindowOffset = 0x24;
constexpr uint16_t PciBridgePrefetchBaseUpperOffset = 0x28;
constexpr uint16_t PciBridgePrefetchLimitUpperOffset = 0x2c;
constexpr uint16_t PciSubsystemOffset = 0x2c;
constexpr uint16_t PciBridgeIoUpperOffset = 0x30;
constexpr uint16_t PciExpansionRomOffset = 0x30;
constexpr uint16_t PciCapabilityOffset = 0x34;
constexpr uint16_t PciBridgeControlOffset = 0x3c;
constexpr uint16_t PciInterruptOffset = 0x3c;

constexpr unsigned PciByteBits = 8;
constexpr unsigned PciWordBits = 16;
constexpr unsigned PciRegisterBits = 32;
constexpr unsigned PciRegisterBytes = 4;
constexpr uint32_t PciByteMask = 0xff;
constexpr uint32_t PciWordMask = 0xffff;
constexpr unsigned PciClassShift = 24;
constexpr unsigned PciSubclassShift = 16;
constexpr unsigned PciHeaderTypeShift = 16;
constexpr uint8_t PciHeaderKindMask = 0x7f;
constexpr uint8_t PciEndpointHeader = 0;
constexpr uint8_t PciBridgeHeader = 1;
constexpr uint8_t PciCardBusHeader = 2;
constexpr unsigned PciEndpointBarCount = 6;
constexpr unsigned PciBridgeBarCount = 2;
constexpr uint32_t PciBarIo = 1;
constexpr uint32_t PciBarIoAddressMask = ~3u;
constexpr unsigned PciBarMemoryTypeShift = 1;
constexpr uint32_t PciBarMemoryTypeMask = 3;
constexpr unsigned PciBarMemory20 = 1;
constexpr unsigned PciBarMemory64 = 2;
constexpr uint32_t PciBarPrefetchable = 8;
constexpr uint32_t PciBarMemoryAddressMask = ~0xfu;
constexpr uint32_t PciRomAddressMask = ~0x7ffu;
constexpr uint32_t PciRomEnabled = 1;

constexpr uint32_t PciIoWindowAddressMask = 0xf0;
constexpr uint32_t PciIoWindowLimitLowBits = 0xfff;
constexpr uint32_t PciMemoryWindowAddressMask = 0xfff0;
constexpr uint32_t PciMemoryWindowLimitLowBits = 0xfffff;
constexpr uint32_t PciWindowTypeMask = 0xf;
constexpr uint32_t PciIoWindow32 = 1;
constexpr uint32_t PciPrefetchWindow64 = 1;

constexpr uint32_t PciStatusHasCapabilities = 1u << 20;
constexpr uint8_t PciCapabilityStart = 0x40;
constexpr uint8_t PciCapabilityPointerMask = 0xfc;
constexpr unsigned PciCapabilityVisitLimit = 48;
constexpr unsigned PciCapabilityFirstPayloadOffset = 4;
constexpr unsigned PciCapabilitySecondPayloadOffset = 8;
constexpr unsigned PciPowerManagementCapability = 0x01;
constexpr unsigned PciMsiCapability = 0x05;
constexpr unsigned PciBridgeSubsystemIdCapability = 0x0d;
constexpr unsigned PciExpressCapability = 0x10;
constexpr unsigned PciMsiXCapability = 0x11;
constexpr uint16_t PciPowerManagementVersionMask = 7;
constexpr uint32_t PciPowerStateMask = 3;
constexpr uint16_t PciMsi64Bit = 1u << 7;
constexpr uint16_t PciMsiMaskable = 1u << 8;
constexpr uint16_t PciMsiEnabled = 1;
constexpr unsigned PciMsiVectorsEnabledShift = 4;
constexpr unsigned PciMsiVectorsCapableShift = 1;
constexpr uint16_t PciMsiVectorExponentMask = 7;
constexpr uint16_t PciMsiXTableSizeMask = 0x7ff;
constexpr uint32_t PciMsiXBarIndexMask = 7;
constexpr uint16_t PciMsiXEnabled = 1u << 15;
constexpr uint16_t PciMsiXFunctionMasked = 1u << 14;
constexpr unsigned PciExpressTypeShift = 4;
constexpr uint16_t PciExpressTypeMask = 0xf;
constexpr uint16_t PciExpressVersionMask = 0xf;
constexpr uint16_t PciExpressSlotImplemented = 1u << 8;
constexpr unsigned PciExpressRootComplexEndpoint = 9;
constexpr unsigned PciExpressRootComplexEventCollector = 10;
constexpr unsigned PciExpressMinimumPayloadBytes = 128;
constexpr uint32_t PciExpressPayloadExponentMask = 7;
constexpr unsigned PciExpressPayloadSizeShift = 5;
constexpr unsigned PciExpressReadRequestSizeShift = 12;
constexpr uint32_t PciExpressLinkSpeedMask = 0xf;
constexpr unsigned PciExpressLinkWidthShift = 4;
constexpr uint32_t PciExpressLinkWidthMask = 0x3f;
constexpr unsigned PciExpressAspmSupportShift = 10;
constexpr uint32_t PciExpressAspmSupportMask = 3;
constexpr unsigned PciExpressLinkCapabilitiesOffset = 0x0c;
constexpr unsigned PciExpressLinkStatusRegisterOffset = 0x10;

constexpr uint16_t PciExtendedCapabilityStart = 0x100;
constexpr uint16_t PciExtendedConfigBytes = 0x1000;
constexpr unsigned PciExtendedCapabilityVisitLimit = 96;
constexpr uint32_t PciUnreadableRegister = 0xffffffffu;
constexpr unsigned PciExtendedCapabilityVersionMask = 0xf;
constexpr unsigned PciExtendedCapabilityNextShift = 20;
constexpr uint16_t PciExtendedCapabilityPointerMask = 0xffc;
constexpr unsigned PciVendorSpecificCapability = 0x0b;
constexpr unsigned PciAccessControlServicesCapability = 0x0d;
constexpr unsigned PciSingleRootIoVirtualizationCapability = 0x10;
constexpr unsigned PciResizableBarCapability = 0x15;
constexpr unsigned PciDesignatedVendorSpecificCapability = 0x23;
constexpr unsigned PciVirtualFunctionResizableBarCapability = 0x24;
constexpr unsigned PciSriovVfCountsOffset = 0x0c;
constexpr uint32_t PciVendorSpecificRevisionMask = 0xf;
constexpr unsigned PciVendorSpecificLengthShift = 20;
constexpr unsigned PciResizableBarCapabilityOffset = 4;
constexpr unsigned PciResizableBarControlOffset = 8;
constexpr unsigned PciResizableBarEntryBytes = 8;
constexpr unsigned PciResizableBarCountShift = 5;
constexpr uint32_t PciResizableBarCountMask = 7;
constexpr unsigned PciResizableBarSupportedSizeShift = 4;
constexpr unsigned PciResizableBarLowSizeBitCount = 28;
constexpr int PciResizableBarSizeBitCount = 44;
constexpr uint32_t PciResizableBarIndexMask = 7;
constexpr unsigned PciResizableBarMinimumSizeShift = 20;
constexpr uint32_t PciResizableBarCurrentSizeMask = 0x3f;

struct PciFunctionHeader {
    uint32_t vendorDevice;
    uint32_t commandStatus;
    uint32_t classRevision;
    uint8_t headerType;
};

template <class Read>
PciFunctionHeader ReadPciFunctionHeader(Read& read) {
    return {read(PciVendorDeviceOffset), read(PciCommandStatusOffset), read(PciClassRevisionOffset),
            uint8_t(read(PciHeaderTypeRegisterOffset) >> PciHeaderTypeShift)};
}

template <class Read>
void FormatPciIdentity(HwText& t, uint8_t bus, uint8_t dev, uint8_t fn, const PciFunctionHeader& registers,
                       uint8_t header, Read& read) {
    t.str("pci ");
    t.hex(bus, 2);
    t.ch(':');
    t.hex(dev, 2);
    t.ch('.');
    t.hex(fn, 1);
    t.ch(' ');
    t.hex(registers.vendorDevice & PciWordMask, 4);
    t.ch(':');
    t.hex(registers.vendorDevice >> PciWordBits, 4);
    t.str(" rev ");
    t.hex(registers.classRevision & PciByteMask, 2);
    t.str(" class ");
    t.hex(registers.classRevision >> PciByteBits, 6);
    t.ch(' ');
    t.str(HwPciClassName(uint8_t(registers.classRevision >> PciClassShift),
                         uint8_t(registers.classRevision >> PciSubclassShift)));
    t.str(" hdr ");
    t.hex(registers.headerType, 2);
    if (header == PciEndpointHeader) {
        const uint32_t subsystem = read(PciSubsystemOffset);
        t.str(" subsys ");
        t.hex(subsystem & PciWordMask, 4);
        t.ch(':');
        t.hex(subsystem >> PciWordBits, 4);
    }
    t.str(" cmd ");
    t.hex(registers.commandStatus & PciWordMask, 4);
    t.str(" sts ");
    t.hex(registers.commandStatus >> PciWordBits, 4);
    const uint32_t irq = read(PciInterruptOffset);
    t.str(" intpin ");
    t.dec((irq >> PciByteBits) & PciByteMask);
    t.str(" intline ");
    t.dec(irq & PciByteMask);
    t.end();
}

template <class Read>
void FormatPciBars(HwText& t, uint8_t header, Read& read) {
    const unsigned bars = header == PciEndpointHeader ? PciEndpointBarCount
                          : header == PciBridgeHeader ? PciBridgeBarCount
                                                      : 0;
    for (unsigned i = 0; i < bars; ++i) {
        const uint32_t lo = read(uint16_t(PciBarOffset + i * PciRegisterBytes));
        if (!lo) continue; // unimplemented or unassigned 32-bit BAR
        t.str("  bar");
        t.dec(i);
        t.ch(' ');
        if (lo & PciBarIo) {
            t.str("io base ");
            t.hx(lo & PciBarIoAddressMask, 4);
            t.end();
            continue;
        }
        const unsigned type = (lo >> PciBarMemoryTypeShift) & PciBarMemoryTypeMask;
        const bool pref = (lo & PciBarPrefetchable) != 0;
        uint64_t base = lo & PciBarMemoryAddressMask;
        if (type == PciBarMemory64 && i + 1 < bars) {
            base |= uint64_t(read(uint16_t(PciBarOffset + (i + 1) * PciRegisterBytes))) << PciRegisterBits;
        }
        t.str(type == PciBarMemory64 ? "mem64" : type == PciBarMemory20 ? "mem20" : "mem32");
        t.str(pref ? " pref" : " nonpref");
        t.str(" base ");
        t.hx(base, type == PciBarMemory64 ? 16 : 8);
        if (base) {
            // Alignment bounds the size from above (BARs are naturally aligned).
            uint64_t align = base & (~base + 1);
            t.str(" align_max ");
            t.size(align);
        } else
            t.str(" unassigned");
        t.end();
        if (type == PciBarMemory64) ++i;
    }
    if (header == PciEndpointHeader) {
        const uint32_t rom = read(PciExpansionRomOffset);
        if (rom & PciRomAddressMask) {
            t.str("  rom base ");
            t.hx(rom & PciRomAddressMask, 8);
            t.str(rom & PciRomEnabled ? " enabled" : " disabled");
            t.end();
        }
    }
}

inline void FormatPciMemoryWindow(HwText& t, uint64_t base, uint64_t limit, unsigned digits) {
    if (base > limit) {
        t.str("disabled");
    } else {
        t.hx(base, digits);
        t.ch('-');
        t.hx(limit, digits);
        t.str(" (");
        t.size(limit - base + 1);
        t.ch(')');
    }
    t.end();
}

template <class Read>
void FormatPciBridgeWindows(HwText& t, Read& read) {
    const uint32_t buses = read(PciBridgeBusNumbersOffset);
    t.str("  bridge pri ");
    t.hex(buses & PciByteMask, 2);
    t.str(" sec ");
    t.hex((buses >> PciByteBits) & PciByteMask, 2);
    t.str(" sub ");
    t.hex((buses >> PciWordBits) & PciByteMask, 2);
    t.end();
    const uint32_t io = read(PciBridgeIoWindowOffset);
    const uint32_t ioUpper = read(PciBridgeIoUpperOffset);
    uint32_t ioBase = (io & PciIoWindowAddressMask) << PciByteBits;
    uint32_t ioLimit = (((io >> PciByteBits) & PciIoWindowAddressMask) << PciByteBits) |
                       PciIoWindowLimitLowBits;
    if ((io & PciWindowTypeMask) == PciIoWindow32) {
        ioBase |= (ioUpper & PciWordMask) << PciWordBits;
        ioLimit |= (ioUpper >> PciWordBits) << PciWordBits;
    }
    t.str("  window io ");
    if (ioBase <= ioLimit) {
        t.hx(ioBase, 4);
        t.ch('-');
        t.hx(ioLimit, 4);
    } else
        t.str("disabled");
    t.end();
    const uint32_t mem = read(PciBridgeMemoryWindowOffset);
    const uint32_t memBase = (mem & PciMemoryWindowAddressMask) << PciWordBits;
    const uint32_t memLimit = (((mem >> PciWordBits) & PciMemoryWindowAddressMask) << PciWordBits) |
                              PciMemoryWindowLimitLowBits;
    t.str("  window mem ");
    FormatPciMemoryWindow(t, memBase, memLimit, 8);
    const uint32_t pref = read(PciBridgePrefetchWindowOffset);
    uint64_t prefBase = uint64_t(pref & PciMemoryWindowAddressMask) << PciWordBits;
    uint64_t prefLimit = (uint64_t((pref >> PciWordBits) & PciMemoryWindowAddressMask) << PciWordBits) |
                         PciMemoryWindowLimitLowBits;
    const bool pref64 = (pref & PciWindowTypeMask) == PciPrefetchWindow64;
    if (pref64) {
        prefBase |= uint64_t(read(PciBridgePrefetchBaseUpperOffset)) << PciRegisterBits;
        prefLimit |= uint64_t(read(PciBridgePrefetchLimitUpperOffset)) << PciRegisterBits;
    }
    t.str("  window pref");
    t.str(pref64 ? "64 " : "32 ");
    FormatPciMemoryWindow(t, prefBase, prefLimit, 16);
    t.str("  bridge control ");
    t.hex(read(PciBridgeControlOffset) >> PciWordBits, 4);
    t.end();
}

template <class Read>
void FormatPciExpressCapability(HwText& t, uint8_t ptr, uint16_t control, Read& read) {
    const unsigned type = (control >> PciExpressTypeShift) & PciExpressTypeMask;
    t.str(" v");
    t.dec(control & PciExpressVersionMask);
    t.ch(' ');
    t.str(HwPcieTypeName(type));
    const uint32_t deviceCapabilities = read(uint16_t(ptr + PciCapabilityFirstPayloadOffset));
    const uint32_t deviceControl = read(uint16_t(ptr + PciCapabilitySecondPayloadOffset));
    t.str(" mps_cap ");
    t.dec(PciExpressMinimumPayloadBytes << (deviceCapabilities & PciExpressPayloadExponentMask));
    t.str(" mps ");
    t.dec(PciExpressMinimumPayloadBytes
          << ((deviceControl >> PciExpressPayloadSizeShift) & PciExpressPayloadExponentMask));
    t.str(" mrrs ");
    t.dec(PciExpressMinimumPayloadBytes
          << ((deviceControl >> PciExpressReadRequestSizeShift) & PciExpressPayloadExponentMask));
    if (type != PciExpressRootComplexEndpoint && type != PciExpressRootComplexEventCollector) {
        const uint32_t linkCapabilities = read(uint16_t(ptr + PciExpressLinkCapabilitiesOffset));
        const uint32_t linkStatus = read(uint16_t(ptr + PciExpressLinkStatusRegisterOffset)) >> PciWordBits;
        t.str(" link_cap gen");
        t.dec(linkCapabilities & PciExpressLinkSpeedMask);
        t.str(" x");
        t.dec((linkCapabilities >> PciExpressLinkWidthShift) & PciExpressLinkWidthMask);
        t.str(" link_sta gen");
        t.dec(linkStatus & PciExpressLinkSpeedMask);
        t.str(" x");
        t.dec((linkStatus >> PciExpressLinkWidthShift) & PciExpressLinkWidthMask);
        t.str(" aspm_cap ");
        t.dec((linkCapabilities >> PciExpressAspmSupportShift) & PciExpressAspmSupportMask);
    }
    if (control & PciExpressSlotImplemented) t.str(" slot");
}

template <class Read>
void FormatPciMsiXCapability(HwText& t, uint8_t ptr, uint16_t control, Read& read) {
    const uint32_t table = read(uint16_t(ptr + PciCapabilityFirstPayloadOffset));
    const uint32_t pendingBits = read(uint16_t(ptr + PciCapabilitySecondPayloadOffset));
    t.str(" table_size ");
    t.dec((control & PciMsiXTableSizeMask) + 1u);
    t.str(" table bar");
    t.dec(table & PciMsiXBarIndexMask);
    t.str("+");
    t.hx(table & ~PciMsiXBarIndexMask);
    t.str(" pba bar");
    t.dec(pendingBits & PciMsiXBarIndexMask);
    t.str("+");
    t.hx(pendingBits & ~PciMsiXBarIndexMask);
    t.str(control & PciMsiXEnabled ? " enabled" : " disabled");
    if (control & PciMsiXFunctionMasked) t.str(" fn_masked");
}

template <class Read>
void FormatPciCapabilities(HwText& t, uint8_t header, uint32_t commandStatus, Read& read) {
    if (!(commandStatus & PciStatusHasCapabilities)) return;
    uint8_t ptr =
        uint8_t(read(header == PciCardBusHeader ? PciCardBusCapabilityOffset : PciCapabilityOffset) &
                PciCapabilityPointerMask);
    for (unsigned n = 0; ptr >= PciCapabilityStart && n < PciCapabilityVisitLimit; ++n) {
        const uint32_t h = read(ptr);
        const unsigned capId = h & PciByteMask;
        const uint16_t control = uint16_t(h >> PciWordBits);
        t.str("  cap ");
        t.hex(ptr, 2);
        t.ch(' ');
        t.str(HwCapName(capId));
        t.str(" id ");
        t.hex(capId, 2);
        if (capId == PciPowerManagementCapability) {
            t.str(" ver ");
            t.dec(control & PciPowerManagementVersionMask);
            t.str(" state D");
            t.dec(read(uint16_t(ptr + PciCapabilityFirstPayloadOffset)) & PciPowerStateMask);
        } else if (capId == PciMsiCapability) {
            t.str(control & PciMsi64Bit ? " 64bit" : " 32bit");
            t.str(control & PciMsiMaskable ? " maskable" : "");
            t.str(" vectors ");
            t.dec(1u << ((control >> PciMsiVectorsEnabledShift) & PciMsiVectorExponentMask));
            t.ch('/');
            t.dec(1u << ((control >> PciMsiVectorsCapableShift) & PciMsiVectorExponentMask));
            t.str(control & PciMsiEnabled ? " enabled" : " disabled");
        } else if (capId == PciMsiXCapability) {
            FormatPciMsiXCapability(t, ptr, control, read);
        } else if (capId == PciExpressCapability) {
            FormatPciExpressCapability(t, ptr, control, read);
        } else if (capId == PciBridgeSubsystemIdCapability) {
            const uint32_t s = read(uint16_t(ptr + PciCapabilityFirstPayloadOffset));
            t.str(" subsys ");
            t.hex(s & PciWordMask, 4);
            t.ch(':');
            t.hex(s >> PciWordBits, 4);
        }
        t.end();
        ptr = uint8_t((h >> PciByteBits) & PciCapabilityPointerMask);
    }
}

template <class Read>
void FormatResizableBarCapability(HwText& t, uint16_t off, Read& read) {
    const unsigned count = (read(uint16_t(off + PciResizableBarControlOffset)) >> PciResizableBarCountShift) &
                           PciResizableBarCountMask;
    t.str(" bars ");
    t.dec(count);
    t.end();
    for (unsigned i = 0; i < count && i < PciEndpointBarCount; ++i) {
        const uint16_t entry = uint16_t(off + i * PciResizableBarEntryBytes);
        const uint32_t capability = read(uint16_t(entry + PciResizableBarCapabilityOffset));
        const uint32_t control = read(uint16_t(entry + PciResizableBarControlOffset));
        // Supported sizes: cap bits 4..31 => 1MB..256TB; ctl bits 16..31 extend beyond.
        const uint64_t supported = uint64_t(capability >> PciResizableBarSupportedSizeShift) |
                                   (uint64_t(control >> PciWordBits) << PciResizableBarLowSizeBitCount);
        t.str("    rebar bar");
        t.dec(control & PciResizableBarIndexMask);
        t.str(" current ");
        // The device controls this field. Values past the last defined size would shift by 64 or more,
        // so they are printed raw.
        const uint32_t currentSize = (control >> PciByteBits) & PciResizableBarCurrentSizeMask;
        if (currentSize < uint32_t(PciResizableBarSizeBitCount)) {
            t.size(uint64_t(1) << (PciResizableBarMinimumSizeShift + currentSize));
        } else {
            t.str("reserved ");
            t.dec(currentSize);
        }
        t.str(" supported_mask ");
        t.hx(supported);
        int lowBit = -1, highBit = -1;
        for (int b = 0; b < PciResizableBarSizeBitCount; ++b)
            if (supported & (uint64_t(1) << b)) {
                if (lowBit < 0) lowBit = b;
                highBit = b;
            }
        if (lowBit >= 0) {
            t.str(" range ");
            t.size(uint64_t(1) << (PciResizableBarMinimumSizeShift + lowBit));
            t.str("..");
            t.size(uint64_t(1) << (PciResizableBarMinimumSizeShift + highBit));
        }
        t.end();
    }
}

template <class Read>
void FormatPciExtendedCapabilities(HwText& t, Read& read) {
    uint16_t off = PciExtendedCapabilityStart;
    for (unsigned n = 0; off >= PciExtendedCapabilityStart && off < PciExtendedConfigBytes &&
                         n < PciExtendedCapabilityVisitLimit;
         ++n) {
        const uint32_t h = read(off);
        if (!h || h == PciUnreadableRegister) break;
        const unsigned capId = h & PciWordMask;
        t.str("  ecap ");
        t.hex(off, 3);
        t.ch(' ');
        t.str(HwExtCapName(capId));
        t.str(" id ");
        t.hex(capId, 4);
        t.str(" v");
        t.dec((h >> PciWordBits) & PciExtendedCapabilityVersionMask);
        if (capId == PciResizableBarCapability || capId == PciVirtualFunctionResizableBarCapability) {
            FormatResizableBarCapability(t, off, read);
        } else if (capId == PciAccessControlServicesCapability) {
            const uint32_t v = read(uint16_t(off + PciCapabilityFirstPayloadOffset));
            t.str(" cap ");
            t.hex(v & PciWordMask, 4);
            t.str(" ctl ");
            t.hex(v >> PciWordBits, 4);
            t.end();
        } else if (capId == PciVendorSpecificCapability || capId == PciDesignatedVendorSpecificCapability) {
            const uint32_t v = read(uint16_t(off + PciCapabilityFirstPayloadOffset));
            t.str(" vsec_id ");
            t.hex(v & PciWordMask, 4);
            t.str(" rev ");
            t.dec((v >> PciWordBits) & PciVendorSpecificRevisionMask);
            t.str(" len ");
            t.dec(v >> PciVendorSpecificLengthShift);
            t.end();
        } else if (capId == PciSingleRootIoVirtualizationCapability) {
            const uint32_t total = read(uint16_t(off + PciSriovVfCountsOffset));
            t.str(" initial_vfs ");
            t.dec(total & PciWordMask);
            t.str(" total_vfs ");
            t.dec(total >> PciWordBits);
            t.end();
        } else
            t.end();
        const uint16_t next =
            uint16_t((h >> PciExtendedCapabilityNextShift) & PciExtendedCapabilityPointerMask);
        if (next <= off) break;
        off = next;
    }
}

} // namespace hw_inventory_detail

// Read must provide uint32_t operator()(uint16_t dwordAlignedOffset).
// Walk the extended capability list only when extended is true.
template <class Read>
[[nodiscard]] bool HwFormatPciFunction(HwText& t, uint8_t bus, uint8_t dev, uint8_t fn, Read read, bool extended) {
    using namespace hw_inventory_detail;
    const auto registers = ReadPciFunctionHeader(read);
    const uint8_t header = registers.headerType & PciHeaderKindMask;
    FormatPciIdentity(t, bus, dev, fn, registers, header, read);
    FormatPciBars(t, header, read);
    if (header == PciBridgeHeader) FormatPciBridgeWindows(t, read);
    FormatPciCapabilities(t, header, registers.commandStatus, read);
    if (extended) FormatPciExtendedCapabilities(t, read);
    return true;
}

struct HwMcfgEntry {uint64_t base;uint16_t segment;uint8_t startBus,endBus;};
// Parse at most capacity MCFG allocation entries from a copied table.
inline uint32_t HwParseMcfg(const uint8_t* table,uint32_t bytes,HwMcfgEntry* out,uint32_t capacity) {
    if(!table || bytes<44)return 0;
    uint32_t count=0;
    for(uint32_t o=44;o+16<=bytes && count<capacity;o+=16) {
        HwMcfgEntry e{};
        for(unsigned i=0;i<8;++i)e.base|=uint64_t(table[o+i])<<(8*i);
        e.segment=uint16_t(table[o+8]|table[o+9]<<8);e.startBus=table[o+10];e.endBus=table[o+11];
        if(e.endBus<e.startBus)continue;
        out[count++]=e;
    }
    return count;
}

inline uint64_t HwLe(const uint8_t* p,unsigned n){uint64_t v=0;for(unsigned i=0;i<n;++i)v|=uint64_t(p[i])<<(8*i);return v;}

inline void HwFormatDmarScopes(HwText& t,const uint8_t* p,uint32_t bytes) {
    for(uint32_t o=0;o+6<=bytes;) {
        const uint8_t type=p[o],length=p[o+1];
        if(length<6 || o+length>bytes)break;
        t.str(" scope:");
        t.str(type==1?"endpoint":type==2?"bridge":type==3?"ioapic":type==4?"hpet":type==5?"acpi-ns":"type?");
        t.ch('(');t.str("id ");t.dec(p[o+4]);t.str(" bus ");t.hex(p[o+5],2);
        for(uint32_t q=o+6;q+2<=uint32_t(o+length);q+=2){t.str(" path ");t.hex(p[q],2);t.ch('.');t.hex(p[q+1],1);}
        t.ch(')');o+=length;
    }
}

// DMAR: remapping hardware summary (DRHD, RMRR, ATSR, RHSA, ANDD, SATC).
[[nodiscard]] inline bool HwFormatDmar(HwText& t,const uint8_t* table,uint32_t bytes) {
    if(!table || bytes<48){t.str("dmar absent\n");return true;}
    t.str("dmar len ");t.dec(bytes);t.str(" host_addr_width ");t.dec(table[36]+1u);
    t.str(" flags ");t.hx(table[37],2);
    if(table[37]&1)t.str(" intr_remap");
    if(table[37]&2)t.str(" x2apic_opt_out");
    if(table[37]&4)t.str(" dma_ctrl_opt_in");
    t.end();
    for(uint32_t o=48;o+4<=bytes;) {
        const uint16_t type=uint16_t(HwLe(table+o,2)),length=uint16_t(HwLe(table+o+2,2));
        if(length<4 || o+length>bytes){t.str("dmar malformed at ");t.dec(o);t.end();break;}
        const uint8_t* s=table+o;
        if(type==0 && length>=16) {
            t.str("dmar drhd flags ");t.hx(s[4],2);if(s[4]&1)t.str(" include_pci_all");
            t.str(" segment ");t.dec(HwLe(s+6,2));t.str(" base ");t.hx(HwLe(s+8,8),8);
            HwFormatDmarScopes(t,s+16,length-16u);
        } else if(type==1 && length>=24) {
            t.str("dmar rmrr segment ");t.dec(HwLe(s+6,2));t.str(" range ");t.hx(HwLe(s+8,8),8);t.ch('-');t.hx(HwLe(s+16,8),8);
            HwFormatDmarScopes(t,s+24,length-24u);
        } else if(type==2 && length>=8) {
            t.str("dmar atsr flags ");t.hx(s[4],2);t.str(" segment ");t.dec(HwLe(s+6,2));
            HwFormatDmarScopes(t,s+8,length-8u);
        } else if(type==3 && length>=20) {
            t.str("dmar rhsa base ");t.hx(HwLe(s+8,8),8);t.str(" proximity ");t.dec(HwLe(s+16,4));
        } else if(type==4 && length>=8) {
            t.str("dmar andd device ");t.dec(s[7]);t.str(" name ");t.raw(reinterpret_cast<const char*>(s+8),length-8u>32?32:length-8u);
        } else {
            t.str("dmar type ");t.dec(type);t.str(" len ");t.dec(length);
        }
        t.end();o+=length;
    }
    return true;
}

inline const char* HwMemoryTypeName(uint32_t type) {
    static const char* names[]={"free","reserved","acpi-reclaim","acpi-nvs","mmio","unusable","kernel",
        "kernel-stack","boot-data","framebuffer","loader-code","initrd"};
    return type<sizeof(names)/sizeof(names[0])?names[type]:"type?";
}
}
