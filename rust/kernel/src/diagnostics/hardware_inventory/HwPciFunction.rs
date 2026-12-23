//! The PCI function formatter: one function's identity, BARs, bridge windows, capability list and
//! extended capability list as inventory text. A straight port of `HwFormatPciFunction` in
//! hw_inventory_format.h (task #121). The reads go through a generic `read`, so the same code runs
//! over a live reader (the C++ facade's replay, `HwPciTranscript`) and over a test space.
//!
//! The reads happen in the C++ order, duplicates included, and only where the C++ made them: the
//! walks are bounded by the visit limits in HwPciRegisters, so a list that loops ends.
//! Concept: docs/os-concepts/pci-configuration-space.md.
#![forbid(unsafe_code)]

use super::HwInventoryNames::{cap_name, ext_cap_name, pci_class_name, pcie_type_name};
use super::HwPciRegisters::*;
use super::HwText::HwText;

/// The bus, device and function numbers of the function, printed in hex.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PciFunctionAddress {
    pub bus: u8,
    pub device: u8,
    pub function: u8,
}

/// The header dwords the identity and the walks start from.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct PciFunctionHeader {
    vendor_device: u32,
    command_status: u32,
    class_revision: u32,
    header_type: u8,
}

/// The formatter's read order is the header's first: vendor, command, class, header type.
fn read_pci_function_header(read: &mut impl FnMut(PciConfigOffset) -> u32) -> PciFunctionHeader {
    let vendor_device = read(PciVendorDeviceOffset);
    let command_status = read(PciCommandStatusOffset);
    let class_revision = read(PciClassRevisionOffset);
    let header_register = read(PciHeaderTypeRegisterOffset);
    PciFunctionHeader {
        vendor_device,
        command_status,
        class_revision,
        header_type: byte_at(header_register, PciHeaderTypeShift),
    }
}

fn format_pci_identity(
    text: &mut HwText<'_>,
    address: PciFunctionAddress,
    registers: PciFunctionHeader,
    header: u8,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    text.string(b"pci ");
    text.hex(u64::from(address.bus), PciByteDigits);
    text.ch(b':');
    text.hex(u64::from(address.device), PciByteDigits);
    text.ch(b'.');
    text.hex(u64::from(address.function), PciFunctionDigits);
    text.ch(b' ');
    text.hex(
        u64::from(registers.vendor_device & PciWordMask),
        PciWordDigits,
    );
    text.ch(b':');
    text.hex(
        u64::from(registers.vendor_device >> PciWordBits),
        PciWordDigits,
    );
    text.string(b" rev ");
    text.hex(
        u64::from(registers.class_revision & PciByteMask),
        PciByteDigits,
    );
    text.string(b" class ");
    text.hex(
        u64::from(registers.class_revision >> PciByteBits),
        PciClassDigits,
    );
    text.ch(b' ');
    let class_name = pci_class_name(
        byte_at(registers.class_revision, PciClassShift),
        byte_at(registers.class_revision, PciSubclassShift),
    );
    text.string(class_name.text());
    text.string(b" hdr ");
    text.hex(u64::from(registers.header_type), PciByteDigits);
    if header == PciEndpointHeader {
        let subsystem = read(PciSubsystemOffset);
        text.string(b" subsys ");
        text.hex(u64::from(subsystem & PciWordMask), PciWordDigits);
        text.ch(b':');
        text.hex(u64::from(subsystem >> PciWordBits), PciWordDigits);
    }
    text.string(b" cmd ");
    text.hex(
        u64::from(registers.command_status & PciWordMask),
        PciWordDigits,
    );
    text.string(b" sts ");
    text.hex(
        u64::from(registers.command_status >> PciWordBits),
        PciWordDigits,
    );
    let interrupt = read(PciInterruptOffset);
    text.string(b" intpin ");
    text.dec(u64::from((interrupt >> PciByteBits) & PciByteMask));
    text.string(b" intline ");
    text.dec(u64::from(interrupt & PciByteMask));
    text.end();
}

/// The number of base address registers a header kind has; other kinds have none.
fn bar_count(header: u8) -> u32 {
    if header == PciEndpointHeader {
        PciEndpointBarCount
    } else if header == PciBridgeHeader {
        PciBridgeBarCount
    } else {
        0
    }
}

fn format_pci_bars(
    text: &mut HwText<'_>,
    header: u8,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    let bars = bar_count(header);
    let mut index = 0u32;
    while index < bars {
        let low = read(register_at(PciBarOffset, index));
        if low == 0 {
            // Unimplemented or unassigned 32-bit BAR.
            index += 1;
            continue;
        }
        text.string(b"  bar");
        text.dec(u64::from(index));
        text.ch(b' ');
        if low & PciBarIo != 0 {
            text.string(b"io base ");
            text.hx(u64::from(low & PciBarIoAddressMask), PciWordDigits);
            text.end();
            index += 1;
            continue;
        }
        let memory_type = (low >> PciBarMemoryTypeShift) & PciBarMemoryTypeMask;
        let prefetchable = low & PciBarPrefetchable != 0;
        let mut base = u64::from(low & PciBarMemoryAddressMask);
        let is_64_bit = memory_type == PciBarMemory64;
        if is_64_bit && index + 1 < bars {
            base |= u64::from(read(register_at(PciBarOffset, index + 1))) << PciRegisterBits;
        }
        if is_64_bit {
            text.string(b"mem64");
        } else if memory_type == PciBarMemory20 {
            text.string(b"mem20");
        } else {
            text.string(b"mem32");
        }
        if prefetchable {
            text.string(b" pref");
        } else {
            text.string(b" nonpref");
        }
        text.string(b" base ");
        text.hx(
            base,
            if is_64_bit {
                PciBar64Digits
            } else {
                PciBar32Digits
            },
        );
        if base != 0 {
            // BARs are naturally aligned, so the lowest set bit bounds the size from above.
            let alignment = base & base.wrapping_neg();
            text.string(b" align_max ");
            text.size(alignment);
        } else {
            text.string(b" unassigned");
        }
        text.end();
        if is_64_bit {
            // The upper half was consumed with the lower one.
            index += 1;
        }
        index += 1;
    }
    if header == PciEndpointHeader {
        let rom = read(PciExpansionRomOffset);
        if rom & PciRomAddressMask != 0 {
            text.string(b"  rom base ");
            text.hx(u64::from(rom & PciRomAddressMask), PciBar32Digits);
            if rom & PciRomEnabled != 0 {
                text.string(b" enabled");
            } else {
                text.string(b" disabled");
            }
            text.end();
        }
    }
}

/// One bridge window: `disabled` when the base is above the limit, else base-limit and its size.
fn format_memory_window(text: &mut HwText<'_>, base: u64, limit: u64, digits: u32) {
    if base > limit {
        text.string(b"disabled");
    } else {
        text.hx(base, digits);
        text.ch(b'-');
        text.hx(limit, digits);
        text.string(b" (");
        text.size(limit.wrapping_sub(base).wrapping_add(1));
        text.ch(b')');
    }
    text.end();
}

fn format_bridge_windows(text: &mut HwText<'_>, read: &mut impl FnMut(PciConfigOffset) -> u32) {
    let buses = read(PciBridgeBusNumbersOffset);
    text.string(b"  bridge pri ");
    text.hex(u64::from(buses & PciByteMask), PciByteDigits);
    text.string(b" sec ");
    text.hex(
        u64::from((buses >> PciByteBits) & PciByteMask),
        PciByteDigits,
    );
    text.string(b" sub ");
    text.hex(
        u64::from((buses >> PciWordBits) & PciByteMask),
        PciByteDigits,
    );
    text.end();

    let io = read(PciBridgeIoWindowOffset);
    let io_upper = read(PciBridgeIoUpperOffset);
    let mut io_base = (io & PciIoWindowAddressMask) << PciByteBits;
    let mut io_limit =
        (((io >> PciByteBits) & PciIoWindowAddressMask) << PciByteBits) | PciIoWindowLimitLowBits;
    if io & PciWindowTypeMask == PciIoWindow32 {
        io_base |= (io_upper & PciWordMask) << PciWordBits;
        io_limit |= (io_upper >> PciWordBits) << PciWordBits;
    }
    text.string(b"  window io ");
    if io_base <= io_limit {
        text.hx(u64::from(io_base), PciWordDigits);
        text.ch(b'-');
        text.hx(u64::from(io_limit), PciWordDigits);
    } else {
        text.string(b"disabled");
    }
    text.end();

    let memory = read(PciBridgeMemoryWindowOffset);
    let memory_base = (memory & PciMemoryWindowAddressMask) << PciWordBits;
    let memory_limit = (((memory >> PciWordBits) & PciMemoryWindowAddressMask) << PciWordBits)
        | PciMemoryWindowLimitLowBits;
    text.string(b"  window mem ");
    format_memory_window(
        text,
        u64::from(memory_base),
        u64::from(memory_limit),
        PciWindow32Digits,
    );

    let prefetch = read(PciBridgePrefetchWindowOffset);
    let mut prefetch_base = u64::from((prefetch & PciMemoryWindowAddressMask) << PciWordBits);
    let mut prefetch_limit = u64::from(
        (((prefetch >> PciWordBits) & PciMemoryWindowAddressMask) << PciWordBits)
            | PciMemoryWindowLimitLowBits,
    );
    let prefetch_64 = prefetch & PciWindowTypeMask == PciPrefetchWindow64;
    if prefetch_64 {
        prefetch_base |= u64::from(read(PciBridgePrefetchBaseUpperOffset)) << PciRegisterBits;
        prefetch_limit |= u64::from(read(PciBridgePrefetchLimitUpperOffset)) << PciRegisterBits;
    }
    text.string(b"  window pref");
    if prefetch_64 {
        text.string(b"64 ");
    } else {
        text.string(b"32 ");
    }
    format_memory_window(text, prefetch_base, prefetch_limit, PciWindow64Digits);

    text.string(b"  bridge control ");
    text.hex(
        u64::from(read(PciBridgeControlOffset) >> PciWordBits),
        PciWordDigits,
    );
    text.end();
}

fn format_pci_express_capability(
    text: &mut HwText<'_>,
    pointer: PciConfigOffset,
    control: u32,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    let device_type = (control >> PciExpressTypeShift) & PciExpressTypeMask;
    text.string(b" v");
    text.dec(u64::from(control & PciExpressVersionMask));
    text.ch(b' ');
    text.string(pcie_type_name(device_type).text());
    let device_capabilities = read(pointer.plus(PciCapabilityFirstPayloadOffset));
    let device_control = read(pointer.plus(PciCapabilitySecondPayloadOffset));
    text.string(b" mps_cap ");
    text.dec(u64::from(
        PciExpressMinimumPayloadBytes << (device_capabilities & PciExpressPayloadExponentMask),
    ));
    text.string(b" mps ");
    text.dec(u64::from(
        PciExpressMinimumPayloadBytes
            << ((device_control >> PciExpressPayloadSizeShift) & PciExpressPayloadExponentMask),
    ));
    text.string(b" mrrs ");
    text.dec(u64::from(
        PciExpressMinimumPayloadBytes
            << ((device_control >> PciExpressReadRequestSizeShift) & PciExpressPayloadExponentMask),
    ));
    // Root complex endpoints and event collectors have no link.
    if device_type != PciExpressRootComplexEndpoint
        && device_type != PciExpressRootComplexEventCollector
    {
        let link_capabilities = read(pointer.plus(PciExpressLinkCapabilitiesOffset));
        let link_status = read(pointer.plus(PciExpressLinkStatusRegisterOffset)) >> PciWordBits;
        text.string(b" link_cap gen");
        text.dec(u64::from(link_capabilities & PciExpressLinkSpeedMask));
        text.string(b" x");
        text.dec(u64::from(
            (link_capabilities >> PciExpressLinkWidthShift) & PciExpressLinkWidthMask,
        ));
        text.string(b" link_sta gen");
        text.dec(u64::from(link_status & PciExpressLinkSpeedMask));
        text.string(b" x");
        text.dec(u64::from(
            (link_status >> PciExpressLinkWidthShift) & PciExpressLinkWidthMask,
        ));
        text.string(b" aspm_cap ");
        text.dec(u64::from(
            (link_capabilities >> PciExpressAspmSupportShift) & PciExpressAspmSupportMask,
        ));
    }
    if control & PciExpressSlotImplemented != 0 {
        text.string(b" slot");
    }
}

fn format_pci_msi_x_capability(
    text: &mut HwText<'_>,
    pointer: PciConfigOffset,
    control: u32,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    let table = read(pointer.plus(PciCapabilityFirstPayloadOffset));
    let pending_bits = read(pointer.plus(PciCapabilitySecondPayloadOffset));
    text.string(b" table_size ");
    text.dec(u64::from((control & PciMsiXTableSizeMask) + 1));
    text.string(b" table bar");
    text.dec(u64::from(table & PciMsiXBarIndexMask));
    text.string(b"+");
    text.hx(u64::from(table & !PciMsiXBarIndexMask), PciUnpaddedDigits);
    text.string(b" pba bar");
    text.dec(u64::from(pending_bits & PciMsiXBarIndexMask));
    text.string(b"+");
    text.hx(
        u64::from(pending_bits & !PciMsiXBarIndexMask),
        PciUnpaddedDigits,
    );
    if control & PciMsiXEnabled != 0 {
        text.string(b" enabled");
    } else {
        text.string(b" disabled");
    }
    if control & PciMsiXFunctionMasked != 0 {
        text.string(b" fn_masked");
    }
}

/// The capability pointer, as the header or the previous capability gave it: bits 2 to 7.
fn capability_pointer(register: u32) -> u8 {
    (register & u32::from(PciCapabilityPointerMask)) as u8
}

fn format_pci_capabilities(
    text: &mut HwText<'_>,
    header: u8,
    command_status: u32,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    if command_status & PciStatusHasCapabilities == 0 {
        return;
    }
    let pointer_register = if header == PciCardBusHeader {
        PciCardBusCapabilityOffset
    } else {
        PciCapabilityOffset
    };
    let mut pointer = capability_pointer(read(pointer_register));
    let mut visits = 0u32;
    while pointer >= PciCapabilityStart && visits < PciCapabilityVisitLimit {
        let at = PciConfigOffset::new(u16::from(pointer));
        let header_word = read(at);
        let capability_id = header_word & PciByteMask;
        let control = header_word >> PciWordBits;
        text.string(b"  cap ");
        text.hex(u64::from(pointer), PciByteDigits);
        text.ch(b' ');
        text.string(cap_name(capability_id).text());
        text.string(b" id ");
        text.hex(u64::from(capability_id), PciByteDigits);
        if capability_id == PciPowerManagementCapability {
            text.string(b" ver ");
            text.dec(u64::from(control & PciPowerManagementVersionMask));
            text.string(b" state D");
            let state = read(at.plus(PciCapabilityFirstPayloadOffset)) & PciPowerStateMask;
            text.dec(u64::from(state));
        } else if capability_id == PciMsiCapability {
            if control & PciMsi64Bit != 0 {
                text.string(b" 64bit");
            } else {
                text.string(b" 32bit");
            }
            if control & PciMsiMaskable != 0 {
                text.string(b" maskable");
            }
            text.string(b" vectors ");
            text.dec(u64::from(
                1u32 << ((control >> PciMsiVectorsEnabledShift) & PciMsiVectorExponentMask),
            ));
            text.ch(b'/');
            text.dec(u64::from(
                1u32 << ((control >> PciMsiVectorsCapableShift) & PciMsiVectorExponentMask),
            ));
            if control & PciMsiEnabled != 0 {
                text.string(b" enabled");
            } else {
                text.string(b" disabled");
            }
        } else if capability_id == PciMsiXCapability {
            format_pci_msi_x_capability(text, at, control, read);
        } else if capability_id == PciExpressCapability {
            format_pci_express_capability(text, at, control, read);
        } else if capability_id == PciBridgeSubsystemIdCapability {
            let subsystem = read(at.plus(PciCapabilityFirstPayloadOffset));
            text.string(b" subsys ");
            text.hex(u64::from(subsystem & PciWordMask), PciWordDigits);
            text.ch(b':');
            text.hex(u64::from(subsystem >> PciWordBits), PciWordDigits);
        }
        text.end();
        pointer = capability_pointer(header_word >> PciByteBits);
        visits += 1;
    }
}

fn format_resizable_bar_capability(
    text: &mut HwText<'_>,
    offset: PciConfigOffset,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    let count = (read(offset.plus(PciResizableBarControlOffset)) >> PciResizableBarCountShift)
        & PciResizableBarCountMask;
    text.string(b" bars ");
    text.dec(u64::from(count));
    text.end();
    let mut index = 0u32;
    while index < count && index < PciEndpointBarCount {
        // Entry `index` starts at the list offset plus the entry size (C++ uint16_t arithmetic).
        let entry = offset.plus((index.wrapping_mul(PciResizableBarEntryBytes)) as u16);
        let capability = read(entry.plus(PciResizableBarCapabilityOffset));
        let control = read(entry.plus(PciResizableBarControlOffset));
        // Capability bits 4 to 31 are sizes 1 MB to 2^43 MB; control bits 16 to 31 extend them.
        let supported = u64::from(capability >> PciResizableBarSupportedSizeShift)
            | (u64::from(control >> PciWordBits) << PciResizableBarLowSizeBitCount);
        text.string(b"    rebar bar");
        text.dec(u64::from(control & PciResizableBarIndexMask));
        text.string(b" current ");
        // The device controls this field. Values past the last defined size would shift by 64 or
        // more, so they are printed raw.
        let current_size = (control >> PciByteBits) & PciResizableBarCurrentSizeMask;
        if current_size < PciResizableBarSizeBitCount {
            text.size(1u64 << (PciResizableBarMinimumSizeShift + current_size));
        } else {
            text.string(b"reserved ");
            text.dec(u64::from(current_size));
        }
        text.string(b" supported_mask ");
        text.hx(supported, PciUnpaddedDigits);
        let mut low_bit: Option<u32> = None;
        let mut high_bit: Option<u32> = None;
        for bit in 0..PciResizableBarSizeBitCount {
            if supported & (1u64 << bit) != 0 {
                low_bit.get_or_insert(bit);
                high_bit = Some(bit);
            }
        }
        if let (Some(low), Some(high)) = (low_bit, high_bit) {
            text.string(b" range ");
            text.size(1u64 << (PciResizableBarMinimumSizeShift + low));
            text.string(b"..");
            text.size(1u64 << (PciResizableBarMinimumSizeShift + high));
        }
        text.end();
        index += 1;
    }
}

fn format_pci_extended_capabilities(
    text: &mut HwText<'_>,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
) {
    let mut offset = PciExtendedCapabilityStart;
    let mut visits = 0u32;
    while offset >= PciExtendedCapabilityStart
        && offset.get() < PciExtendedConfigBytes
        && visits < PciExtendedCapabilityVisitLimit
    {
        let header_word = read(offset);
        if header_word == 0 || header_word == PciUnreadableRegister {
            break;
        }
        let capability_id = header_word & PciWordMask;
        text.string(b"  ecap ");
        text.hex(u64::from(offset.get()), PciExtendedOffsetDigits);
        text.ch(b' ');
        text.string(ext_cap_name(capability_id).text());
        text.string(b" id ");
        text.hex(u64::from(capability_id), PciWordDigits);
        text.string(b" v");
        text.dec(u64::from(
            (header_word >> PciWordBits) & PciExtendedCapabilityVersionMask,
        ));
        if capability_id == PciResizableBarCapability
            || capability_id == PciVirtualFunctionResizableBarCapability
        {
            format_resizable_bar_capability(text, offset, read);
        } else if capability_id == PciAccessControlServicesCapability {
            let value = read(offset.plus(PciCapabilityFirstPayloadOffset));
            text.string(b" cap ");
            text.hex(u64::from(value & PciWordMask), PciWordDigits);
            text.string(b" ctl ");
            text.hex(u64::from(value >> PciWordBits), PciWordDigits);
            text.end();
        } else if capability_id == PciVendorSpecificCapability
            || capability_id == PciDesignatedVendorSpecificCapability
        {
            let value = read(offset.plus(PciCapabilityFirstPayloadOffset));
            text.string(b" vsec_id ");
            text.hex(u64::from(value & PciWordMask), PciWordDigits);
            text.string(b" rev ");
            text.dec(u64::from(
                (value >> PciWordBits) & PciVendorSpecificRevisionMask,
            ));
            text.string(b" len ");
            text.dec(u64::from(value >> PciVendorSpecificLengthShift));
            text.end();
        } else if capability_id == PciSingleRootIoVirtualizationCapability {
            let total = read(offset.plus(PciSriovVfCountsOffset));
            text.string(b" initial_vfs ");
            text.dec(u64::from(total & PciWordMask));
            text.string(b" total_vfs ");
            text.dec(u64::from(total >> PciWordBits));
            text.end();
        } else {
            text.end();
        }
        let next = ((header_word >> PciExtendedCapabilityNextShift)
            & PciExtendedCapabilityPointerMask) as u16;
        if PciConfigOffset::new(next) <= offset {
            break;
        }
        offset = PciConfigOffset::new(next);
        visits += 1;
    }
}

/// Formats one PCI function's inventory text, appending to `text`. Every configuration read goes
/// through `read`, in the order the C++ `HwFormatPciFunction` made them. The extended list is walked
/// only when `extended` is set.
pub fn format_pci_function(
    text: &mut HwText<'_>,
    address: PciFunctionAddress,
    read: &mut impl FnMut(PciConfigOffset) -> u32,
    extended: bool,
) {
    let registers = read_pci_function_header(read);
    let header = registers.header_type & PciHeaderKindMask;
    format_pci_identity(text, address, registers, header, read);
    format_pci_bars(text, header, read);
    if header == PciBridgeHeader {
        format_bridge_windows(text, read);
    }
    format_pci_capabilities(text, header, registers.command_status, read);
    if extended {
        format_pci_extended_capabilities(text, read);
    }
}

#[cfg(test)]
mod tests {
    //! Exact text is compared with the C++ by the parity test (rust_parity/hw_inventory_pci): safe
    //! tests cannot read a `MaybeUninit` buffer back. Here: the reads the formatter makes, in order,
    //! and the length and overflow it reports.
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;
    use core::mem::MaybeUninit;

    /// A configuration space of 1024 dwords; a read past it returns all ones, as an absent device does.
    /// Every read's offset is recorded in order.
    struct Space {
        words: Vec<u32>,
        offsets: Vec<u16>,
    }

    impl Space {
        fn new() -> Self {
            Self {
                words: vec![0; 1024],
                offsets: Vec::new(),
            }
        }

        fn read(&mut self, offset: PciConfigOffset) -> u32 {
            self.offsets.push(offset.get());
            self.words
                .get(usize::from(offset.get()) / 4)
                .copied()
                .unwrap_or(PciUnreadableRegister)
        }
    }

    const Address: PciFunctionAddress = PciFunctionAddress {
        bus: 0x2a,
        device: 0x1f,
        function: 7,
    };

    /// Formats function 2a:1f.7 of `space` into a buffer of `capacity` bytes. Returns the length,
    /// the overflow flag, and the offsets read.
    fn format(space: &mut Space, extended: bool, capacity: usize) -> (u32, bool, Vec<u16>) {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); capacity];
        let mut text = HwText::begin(&mut storage);
        format_pci_function(
            &mut text,
            Address,
            &mut |offset| space.read(offset),
            extended,
        );
        let offsets = core::mem::take(&mut space.offsets);
        (text.length(), text.overflow(), offsets)
    }

    #[test]
    fn identity_reads_the_header_then_subsystem_and_interrupt() {
        let mut space = Space::new();
        space.words[0] = 0x220610de;
        space.words[1] = 0x00100007;
        space.words[2] = 0x030000a1;
        space.words[3] = 0x00800000;
        space.words[0x2c / 4] = 0x147e1043;
        space.words[0x3c / 4] = 0x01ff;
        let (length, overflow, offsets) = format(&mut space, false, 16384);
        assert!(!overflow);
        assert!(length > 0);
        // Header 0x00 to 0x0c, the endpoint's subsystem 0x2c, the interrupt 0x3c; no BAR is set, the
        // ROM (0x30) is zero, and the capability walk ends at pointer 0 (status bit 20 is set, but
        // the pointer is zero, below the list start).
        assert_eq!(&offsets[..5], &[0x00, 0x04, 0x08, 0x0c, 0x2c]);
        assert_eq!(offsets[5], 0x3c);
        assert!(offsets.contains(&0x34));
    }

    #[test]
    fn an_all_ones_space_reads_the_unreadable_value_and_stops_the_walks() {
        let mut space = Space::new();
        space.words.clear();
        let (_length, overflow, offsets) = format(&mut space, true, 16384);
        assert!(!overflow);
        assert_eq!(&offsets[..5], &[0x00, 0x04, 0x08, 0x0c, 0x3c]);
        // The extended walk reads 0x100 once and stops at the unreadable value.
        assert_eq!(offsets.last().copied(), Some(0x100));
    }

    #[test]
    fn a_full_buffer_overflows_but_the_reads_are_unchanged() {
        let mut space = Space::new();
        space.words[0] = 0x220610de;
        space.words[0x3c / 4] = 0x01ff;
        let (length, overflow, full_offsets) = format(&mut space, false, 16384);
        let (short_length, short_overflow, short_offsets) = format(&mut space, false, 8);
        assert!(!overflow);
        assert!(short_overflow);
        assert!(short_length < length);
        assert_eq!(full_offsets, short_offsets);
    }

    #[test]
    fn bars_read_each_slot_once_and_the_upper_half_of_a_64_bit_bar_with_it() {
        let mut space = Space::new();
        space.words[0x10 / 4] = 0xe000000c;
        space.words[0x14 / 4] = 1;
        space.words[0x24 / 4] = 4;
        space.words[0x30 / 4] = 0xfff80001;
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 512];
        let mut text = HwText::begin(&mut storage);
        format_pci_bars(&mut text, PciEndpointHeader, &mut |offset| {
            space.read(offset)
        });
        assert!(!text.overflow());
        // Slots 0x10 and 0x14 (bar 0 is 64-bit, its upper half is read with it, and slot 1 is then
        // skipped), 0x18, 0x1c, 0x20 (zero), 0x24 (bar 5, 64-bit with no upper slot), then the ROM.
        assert_eq!(
            space.offsets,
            vec![0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x30]
        );
    }

    #[test]
    fn a_bridge_with_both_windows_64_bit_reads_every_window_register() {
        let mut space = Space::new();
        space.words[0x1c / 4] = 0x0000f101; // 32-bit I/O window: reads the upper halves
        space.words[0x24 / 4] = 0xf1f1e001; // 64-bit prefetch window: reads both upper halves
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 1024];
        let mut text = HwText::begin(&mut storage);
        format_bridge_windows(&mut text, &mut |offset| space.read(offset));
        assert!(!text.overflow());
        assert_eq!(
            space.offsets,
            vec![0x18, 0x1c, 0x30, 0x20, 0x24, 0x28, 0x2c, 0x3c]
        );
    }

    #[test]
    fn a_resizable_bar_entry_is_read_as_two_dwords_per_bar() {
        let mut space = Space::new();
        space.words[0x140 / 4] = 0x16010015;
        space.words[0x148 / 4] = 0x0821;
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 1024];
        let mut text = HwText::begin(&mut storage);
        let offset = PciConfigOffset::new(0x140);
        format_resizable_bar_capability(&mut text, offset, &mut |at| space.read(at));
        assert!(!text.overflow());
        // The control word for the count, then the capability and control of each of the bars the
        // count names (here 1, so one pair).
        assert_eq!(space.offsets, vec![0x148, 0x144, 0x148]);
    }

    /// A current-size field of 44 prints the raw field (`current reserved 44`), the same text the C++
    /// prints. The golden and the parity test pin the text; this pins that the call completes and reads
    /// the same registers.
    #[test]
    fn a_resizable_bar_current_size_past_the_shift_limit_completes_with_the_same_reads() {
        let mut space = Space::new();
        space.words[0x140 / 4] = 0x16010015;
        // Control: one bar (count 1 in bits 5 to 7), current size field 44 in bits 8 to 13.
        space.words[0x148 / 4] = (1 << 5) | (44 << 8);
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 1024];
        let mut text = HwText::begin(&mut storage);
        let offset = PciConfigOffset::new(0x140);
        format_resizable_bar_capability(&mut text, offset, &mut |at| space.read(at));
        assert!(!text.overflow());
        assert_eq!(space.offsets, vec![0x148, 0x144, 0x148]);
    }

    #[test]
    fn each_capability_kind_reads_its_own_payload_words() {
        let mut space = Space::new();
        space.words[0x04 / 4] = 1 << 20;
        space.words[0x34 / 4] = 0x40;
        // MSI-X at 0x40 (table and pending words at 0x44 and 0x48), MSI at 0x50 (no payload read),
        // power management at 0x60 (state at 0x64), and a subsystem ID capability at 0x70 that ends
        // the list with a zero pointer.
        space.words[0x40 / 4] = 0x8002_5011;
        space.words[0x44 / 4] = 0x0000_2003;
        space.words[0x48 / 4] = 0x0000_3005;
        space.words[0x50 / 4] = 0x0185_6005;
        space.words[0x60 / 4] = 0x0000_7001;
        space.words[0x64 / 4] = 0x0000_0003;
        space.words[0x70 / 4] = 0x0000_000d;
        space.words[0x74 / 4] = 0x147e_1043;
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 16384];
        let mut text = HwText::begin(&mut storage);
        format_pci_capabilities(&mut text, PciEndpointHeader, 1 << 20, &mut |at| {
            space.read(at)
        });
        assert!(!text.overflow());
        assert_eq!(
            space.offsets,
            vec![0x34, 0x40, 0x44, 0x48, 0x50, 0x60, 0x64, 0x70, 0x74]
        );
    }

    #[test]
    fn a_capability_walk_that_loops_ends_at_its_visit_limit() {
        let mut space = Space::new();
        space.words[0x04 / 4] = 1 << 20; // capability list present
        space.words[0x34 / 4] = 0x40;
        space.words[0x40 / 4] = 0x00000001 | (0x44 << 8); // power management, next 0x44
        space.words[0x44 / 4] = 0x00000001 | (0x40 << 8); // ... which points back
        // Each visit writes about 32 bytes, so the 48 visits need a buffer of their own.
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 16384];
        let mut text = HwText::begin(&mut storage);
        format_pci_capabilities(&mut text, PciEndpointHeader, 1 << 20, &mut |at| {
            space.read(at)
        });
        assert!(!text.overflow());
        // The pointer register, then one header and one power-state read per visit.
        let visits = usize::try_from(PciCapabilityVisitLimit).unwrap_or(0);
        assert_eq!(space.offsets.len(), 1 + 2 * visits);
    }

    #[test]
    fn an_expansion_rom_without_an_address_prints_nothing() {
        // Firmware can leave the enable bit set with no address assigned.
        for (rom, prints) in [
            (0x0000_0001, false),
            (0x0000_07ff, false),
            (0x0000_0800, true),
        ] {
            let mut space = Space::new();
            space.words[0x30 / 4] = rom;
            let mut storage = vec![MaybeUninit::<u8>::uninit(); 256];
            let mut text = HwText::begin(&mut storage);
            format_pci_bars(&mut text, PciEndpointHeader, &mut |offset| {
                space.read(offset)
            });
            assert_eq!(text.length() != 0, prints, "{rom:#x}");
        }
    }
}
