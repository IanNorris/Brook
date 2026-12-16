//! Register offsets of a generic single-message PCI MSI capability (capability ID 5), and the
//! message control value that enables it. Concept: docs/os-concepts/pci-configuration-space.md.
#![forbid(unsafe_code)]

/// The capability sits in device-specific config space (after the 64-byte standard header), is
/// dword aligned, and must leave room for its largest layout before the end of the 256-byte space.
const MinimumCapabilityOffset: u32 = 0x40;
const MaximumCapabilityOffset: u32 = 0xe8;
const AlignmentMask: u32 = 3;
/// Message control bits: 64-bit address capable, per-vector masking capable, and the multiple
/// message enable field (bits 4 to 6), which this driver keeps at zero: one message.
const Address64Capable: u16 = 1 << 7;
const PerVectorMasking: u16 = 1 << 8;
const MultipleMessageEnable: u16 = 0x70;
const MessageEnable: u16 = 1;
/// Register offsets from the capability start: the data register is at 8 (12 with a 64-bit
/// address); the upper address at 8 only when 64-bit; the mask 4 bytes after the data register
/// (and a 4-byte pending register after that).
const DataOffset32: u32 = 8;
const DataOffset64: u32 = 12;
const UpperAddressOffset: u32 = 8;
const MaskOffset32: u32 = 12;
const MaskOffset64: u32 = 16;

/// Where the optional and mandatory registers sit; zero means the register does not exist.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MsiLayout {
    pub upper: u8,
    pub data: u8,
    pub mask: u8,
    pub enabled: u16,
}

/// The layout for a capability at `offset` with message control `control`, or None when the
/// offset cannot hold an MSI capability.
pub fn msi_registers(offset: u32, control: u16) -> Option<MsiLayout> {
    if !(MinimumCapabilityOffset..=MaximumCapabilityOffset).contains(&offset)
        || offset & AlignmentMask != 0
    {
        return None;
    }
    let wide = control & Address64Capable != 0;
    let masked = control & PerVectorMasking != 0;
    // offset <= 0xe8 and every addend is at most 16, so each sum fits in a byte.
    let register = |added: u32| (offset + added) as u8;
    Some(MsiLayout {
        upper: if wide {
            register(UpperAddressOffset)
        } else {
            0
        },
        data: register(if wide { DataOffset64 } else { DataOffset32 }),
        mask: if masked {
            register(if wide { MaskOffset64 } else { MaskOffset32 })
        } else {
            0
        },
        enabled: (control & !MultipleMessageEnable) | MessageEnable,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A failed call shows up as this all-zero layout, so the assertions fail instead of panicking.
    const NoLayout: MsiLayout = MsiLayout {
        upper: 0,
        data: 0,
        mask: 0,
        enabled: 0,
    };

    #[test]
    fn plain_32_bit_capability() {
        let layout = msi_registers(0x50, 0).unwrap_or(NoLayout);
        assert_eq!(
            layout,
            MsiLayout {
                upper: 0,
                data: 0x58,
                mask: 0,
                enabled: 1
            }
        );
    }

    #[test]
    fn wide_and_masked_capability_moves_the_registers() {
        let layout = msi_registers(
            0x50,
            Address64Capable | PerVectorMasking | MultipleMessageEnable,
        )
        .unwrap_or(NoLayout);
        assert_eq!(
            layout,
            MsiLayout {
                upper: 0x58,
                data: 0x5c,
                mask: 0x60,
                enabled: 0x181
            }
        );
        let masked_only = msi_registers(0x50, PerVectorMasking).unwrap_or(NoLayout);
        assert_eq!((masked_only.data, masked_only.mask), (0x58, 0x5c));
    }

    #[test]
    fn offsets_outside_the_capability_area_are_refused() {
        assert_eq!(msi_registers(0x3c, 0), None);
        assert_eq!(msi_registers(0x41, 0), None);
        assert_eq!(msi_registers(0xec, 0), None);
        assert!(msi_registers(0x40, 0).is_some() && msi_registers(0xe8, 0).is_some());
    }
}
