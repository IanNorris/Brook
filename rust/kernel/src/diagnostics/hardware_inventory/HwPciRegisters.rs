//! The PCI configuration space layout the function formatter reads: register offsets, header kinds,
//! capability ids and the bit fields of each register. Each constant is named for what the register
//! or field means, so the formatter reads as the C++ did.
//! Concept: docs/os-concepts/pci-configuration-space.md.
//! Ported from the constants of hw_inventory_format.h, `hw_inventory_detail` (task #121).
#![forbid(unsafe_code)]

/// A configuration space byte offset, dword aligned for every register the formatter reads. The
/// arithmetic wraps as the C++ `uint16_t` offsets did.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct PciConfigOffset(u16);

impl PciConfigOffset {
    pub const fn new(bytes: u16) -> Self {
        Self(bytes)
    }

    pub const fn get(self) -> u16 {
        self.0
    }

    /// This offset moved on by `bytes`, wrapping at 16 bits.
    pub const fn plus(self, bytes: u16) -> Self {
        Self(self.0.wrapping_add(bytes))
    }
}

/// The value a read returns when the register cannot be read (all ones, as an absent device reads).
pub(crate) const PciUnreadableRegister: u32 = 0xffff_ffff;

pub(crate) const PciVendorDeviceOffset: PciConfigOffset = PciConfigOffset::new(0x00);
pub(crate) const PciCommandStatusOffset: PciConfigOffset = PciConfigOffset::new(0x04);
pub(crate) const PciClassRevisionOffset: PciConfigOffset = PciConfigOffset::new(0x08);
pub(crate) const PciHeaderTypeRegisterOffset: PciConfigOffset = PciConfigOffset::new(0x0c);
pub(crate) const PciBarOffset: PciConfigOffset = PciConfigOffset::new(0x10);
pub(crate) const PciCardBusCapabilityOffset: PciConfigOffset = PciConfigOffset::new(0x14);
pub(crate) const PciBridgeBusNumbersOffset: PciConfigOffset = PciConfigOffset::new(0x18);
pub(crate) const PciBridgeIoWindowOffset: PciConfigOffset = PciConfigOffset::new(0x1c);
pub(crate) const PciBridgeMemoryWindowOffset: PciConfigOffset = PciConfigOffset::new(0x20);
pub(crate) const PciBridgePrefetchWindowOffset: PciConfigOffset = PciConfigOffset::new(0x24);
pub(crate) const PciBridgePrefetchBaseUpperOffset: PciConfigOffset = PciConfigOffset::new(0x28);
pub(crate) const PciBridgePrefetchLimitUpperOffset: PciConfigOffset = PciConfigOffset::new(0x2c);
pub(crate) const PciSubsystemOffset: PciConfigOffset = PciConfigOffset::new(0x2c);
pub(crate) const PciBridgeIoUpperOffset: PciConfigOffset = PciConfigOffset::new(0x30);
pub(crate) const PciExpansionRomOffset: PciConfigOffset = PciConfigOffset::new(0x30);
pub(crate) const PciCapabilityOffset: PciConfigOffset = PciConfigOffset::new(0x34);
pub(crate) const PciBridgeControlOffset: PciConfigOffset = PciConfigOffset::new(0x3c);
pub(crate) const PciInterruptOffset: PciConfigOffset = PciConfigOffset::new(0x3c);

/// Bits per byte, and the byte, word and dword masks of a register value.
pub(crate) const PciByteBits: u32 = 8;
pub(crate) const PciWordBits: u32 = 16;
pub(crate) const PciRegisterBits: u32 = 32;
pub(crate) const PciRegisterBytes: u32 = 4;
pub(crate) const PciByteMask: u32 = 0xff;
pub(crate) const PciWordMask: u32 = 0xffff;
/// Hex digits the formatter prints a byte with, a function number, and a value without padding.
pub(crate) const PciByteDigits: u32 = 2;
pub(crate) const PciFunctionDigits: u32 = 1;
pub(crate) const PciUnpaddedDigits: u32 = 0;
/// Hex digits the formatter prints a 16-bit word with, a 24-bit class code, and a 12-bit extended
/// capability offset.
pub(crate) const PciWordDigits: u32 = 4;
pub(crate) const PciClassDigits: u32 = 6;
pub(crate) const PciExtendedOffsetDigits: u32 = 3;

/// Where the class, subclass and header type sit in the dword registers that hold them.
pub(crate) const PciClassShift: u32 = 24;
pub(crate) const PciSubclassShift: u32 = 16;
pub(crate) const PciHeaderTypeShift: u32 = 16;
pub(crate) const PciHeaderKindMask: u8 = 0x7f;
pub(crate) const PciEndpointHeader: u8 = 0;
pub(crate) const PciBridgeHeader: u8 = 1;
pub(crate) const PciCardBusHeader: u8 = 2;
pub(crate) const PciEndpointBarCount: u32 = 6;
pub(crate) const PciBridgeBarCount: u32 = 2;

/// A base address register: I/O or memory, its type, and the prefetchable bit.
pub(crate) const PciBarIo: u32 = 1;
pub(crate) const PciBarIoAddressMask: u32 = !3;
pub(crate) const PciBarMemoryTypeShift: u32 = 1;
pub(crate) const PciBarMemoryTypeMask: u32 = 3;
pub(crate) const PciBarMemory20: u32 = 1;
pub(crate) const PciBarMemory64: u32 = 2;
pub(crate) const PciBarPrefetchable: u32 = 8;
pub(crate) const PciBarMemoryAddressMask: u32 = !0xf;
/// Digits the formatter prints a 64-bit or a 32-bit BAR base with.
pub(crate) const PciBar64Digits: u32 = 16;
pub(crate) const PciBar32Digits: u32 = 8;
pub(crate) const PciRomAddressMask: u32 = !0x7ff;
pub(crate) const PciRomEnabled: u32 = 1;

/// Bridge I/O and memory windows: base and limit fields, and the window type bits.
pub(crate) const PciIoWindowAddressMask: u32 = 0xf0;
pub(crate) const PciIoWindowLimitLowBits: u32 = 0xfff;
pub(crate) const PciMemoryWindowAddressMask: u32 = 0xfff0;
pub(crate) const PciMemoryWindowLimitLowBits: u32 = 0xfffff;
pub(crate) const PciWindowTypeMask: u32 = 0xf;
pub(crate) const PciIoWindow32: u32 = 1;
pub(crate) const PciPrefetchWindow64: u32 = 1;
/// Digits the formatter prints a 32-bit and a 64-bit window's bounds with.
pub(crate) const PciWindow32Digits: u32 = 8;
pub(crate) const PciWindow64Digits: u32 = 16;

/// The status bit that says the capability list exists, and the walk's start and pointer mask.
pub(crate) const PciStatusHasCapabilities: u32 = 1 << 20;
pub(crate) const PciCapabilityStart: u8 = 0x40;
pub(crate) const PciCapabilityPointerMask: u8 = 0xfc;
/// The most capabilities the walk visits, so a list that loops ends.
pub const PciCapabilityVisitLimit: u32 = 48;
pub(crate) const PciCapabilityFirstPayloadOffset: u16 = 4;
pub(crate) const PciCapabilitySecondPayloadOffset: u16 = 8;

pub(crate) const PciPowerManagementCapability: u32 = 0x01;
pub(crate) const PciMsiCapability: u32 = 0x05;
pub(crate) const PciBridgeSubsystemIdCapability: u32 = 0x0d;
pub(crate) const PciExpressCapability: u32 = 0x10;
pub(crate) const PciMsiXCapability: u32 = 0x11;

pub(crate) const PciPowerManagementVersionMask: u32 = 7;
pub(crate) const PciPowerStateMask: u32 = 3;
pub(crate) const PciMsi64Bit: u32 = 1 << 7;
pub(crate) const PciMsiMaskable: u32 = 1 << 8;
pub(crate) const PciMsiEnabled: u32 = 1;
pub(crate) const PciMsiVectorsEnabledShift: u32 = 4;
pub(crate) const PciMsiVectorsCapableShift: u32 = 1;
pub(crate) const PciMsiVectorExponentMask: u32 = 7;
pub(crate) const PciMsiXTableSizeMask: u32 = 0x7ff;
pub(crate) const PciMsiXBarIndexMask: u32 = 7;
pub(crate) const PciMsiXEnabled: u32 = 1 << 15;
pub(crate) const PciMsiXFunctionMasked: u32 = 1 << 14;

/// PCI Express capability: device type, version, payload and request sizes, and link fields.
pub(crate) const PciExpressTypeShift: u32 = 4;
pub(crate) const PciExpressTypeMask: u32 = 0xf;
pub(crate) const PciExpressVersionMask: u32 = 0xf;
pub(crate) const PciExpressSlotImplemented: u32 = 1 << 8;
pub(crate) const PciExpressRootComplexEndpoint: u32 = 9;
pub(crate) const PciExpressRootComplexEventCollector: u32 = 10;
/// The smallest payload size; the payload fields are powers of two from it.
pub(crate) const PciExpressMinimumPayloadBytes: u32 = 128;
pub(crate) const PciExpressPayloadExponentMask: u32 = 7;
pub(crate) const PciExpressPayloadSizeShift: u32 = 5;
pub(crate) const PciExpressReadRequestSizeShift: u32 = 12;
pub(crate) const PciExpressLinkSpeedMask: u32 = 0xf;
pub(crate) const PciExpressLinkWidthShift: u32 = 4;
pub(crate) const PciExpressLinkWidthMask: u32 = 0x3f;
pub(crate) const PciExpressAspmSupportShift: u32 = 10;
pub(crate) const PciExpressAspmSupportMask: u32 = 3;
pub(crate) const PciExpressLinkCapabilitiesOffset: u16 = 0x0c;
pub(crate) const PciExpressLinkStatusRegisterOffset: u16 = 0x10;

/// Extended configuration space: the list starts at 0x100 and ends below 4 KiB.
pub(crate) const PciExtendedCapabilityStart: PciConfigOffset = PciConfigOffset::new(0x100);
pub(crate) const PciExtendedConfigBytes: u16 = 0x1000;
pub const PciExtendedCapabilityVisitLimit: u32 = 96;
pub(crate) const PciExtendedCapabilityVersionMask: u32 = 0xf;
pub(crate) const PciExtendedCapabilityNextShift: u32 = 20;
pub(crate) const PciExtendedCapabilityPointerMask: u32 = 0xffc;

pub(crate) const PciVendorSpecificCapability: u32 = 0x0b;
pub(crate) const PciAccessControlServicesCapability: u32 = 0x0d;
pub(crate) const PciSingleRootIoVirtualizationCapability: u32 = 0x10;
pub(crate) const PciResizableBarCapability: u32 = 0x15;
pub(crate) const PciDesignatedVendorSpecificCapability: u32 = 0x23;
pub(crate) const PciVirtualFunctionResizableBarCapability: u32 = 0x24;
pub(crate) const PciSriovVfCountsOffset: u16 = 0x0c;
pub(crate) const PciVendorSpecificRevisionMask: u32 = 0xf;
pub(crate) const PciVendorSpecificLengthShift: u32 = 20;

/// Resizable BAR: a control word with the BAR count, and one entry of two dwords per BAR.
pub(crate) const PciResizableBarCapabilityOffset: u16 = 4;
pub(crate) const PciResizableBarControlOffset: u16 = 8;
pub(crate) const PciResizableBarEntryBytes: u32 = 8;
pub(crate) const PciResizableBarCountShift: u32 = 5;
pub(crate) const PciResizableBarCountMask: u32 = 7;
pub(crate) const PciResizableBarSupportedSizeShift: u32 = 4;
pub(crate) const PciResizableBarLowSizeBitCount: u32 = 28;
/// The supported-size mask has bits 0 to 43; bit `b` means a size of 2^(20 + b) bytes.
pub(crate) const PciResizableBarSizeBitCount: u32 = 44;
pub(crate) const PciResizableBarIndexMask: u32 = 7;
pub(crate) const PciResizableBarMinimumSizeShift: u32 = 20;
pub(crate) const PciResizableBarCurrentSizeMask: u32 = 0x3f;

/// The offset of the `index`th dword register that follows `base`, as the C++ `uint16_t` sum gave it.
pub(crate) fn register_at(base: PciConfigOffset, index: u32) -> PciConfigOffset {
    base.plus((index.wrapping_mul(PciRegisterBytes)) as u16)
}

/// The byte of `value` that starts at bit `shift`, as the C++ `uint8_t(value >> shift)` gave it.
pub(crate) fn byte_at(value: u32, shift: u32) -> u8 {
    ((value >> shift) & PciByteMask) as u8
}
