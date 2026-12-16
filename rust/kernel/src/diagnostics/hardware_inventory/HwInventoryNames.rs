//! The short names the hardware inventory prints for PCI classes, PCI Express types, capability ids
//! and memory map types. Each name is returned by value as a fixed array of bytes, zero padded (so
//! NUL terminated), and C++ prints it as it printed the original literal.
//! Concept: docs/os-concepts/pci-configuration-space.md.
//! Ported from src/kernel/src/hw_inventory_format.h (task #52).
#![forbid(unsafe_code)]

/// The name printed for an id this table does not know.
const UnknownClass: &[u8] = b"other";
const UnknownPcieType: &[u8] = b"reserved";
const UnknownExtendedCapability: &[u8] = b"ext";
const UnknownCapability: &[u8] = b"cap";
const UnknownMemoryType: &[u8] = b"type?";

/// Bytes of a returned name, terminator included: the longest name is 15 characters.
pub const NameBytes: usize = 16;

/// A name as the fixed array C++ receives: its characters, then zeros (so NUL terminated). A name that
/// would not leave room for the terminator is cut, which no name in this module needs.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Name {
    pub bytes: [u8; NameBytes],
}

impl Name {
    pub fn new(text: &[u8]) -> Self {
        let mut bytes = [0u8; NameBytes];
        for (slot, &byte) in bytes.iter_mut().take(NameBytes - 1).zip(text) {
            *slot = byte;
        }
        Self { bytes }
    }

    /// The characters before the terminator.
    pub fn text(&self) -> &[u8] {
        let end = self
            .bytes
            .iter()
            .position(|&byte| byte == 0)
            .unwrap_or(NameBytes);
        self.bytes.get(..end).unwrap_or(&[])
    }
}

/// PCI base class codes (offset 0x0b of the header) and the subclasses that get their own name.
const ClassStorage: u8 = 0x01;
const ClassNetwork: u8 = 0x02;
const ClassDisplay: u8 = 0x03;
const ClassMultimedia: u8 = 0x04;
const ClassMemory: u8 = 0x05;
const ClassBridge: u8 = 0x06;
const ClassCommunication: u8 = 0x07;
const ClassSystem: u8 = 0x08;
const ClassSerialBus: u8 = 0x0c;
const ClassWireless: u8 = 0x0d;
const ClassCrypto: u8 = 0x10;
const ClassSignal: u8 = 0x11;
const ClassAccelerator: u8 = 0x12;
const ClassInstrumentation: u8 = 0x13;
const StorageSata: u8 = 0x06;
const StorageNvme: u8 = 0x08;
const StorageRaid: u8 = 0x04;
const DisplayVga: u8 = 0x00;
const Display3d: u8 = 0x02;
const MultimediaHdAudio: u8 = 0x03;
const BridgeHost: u8 = 0x00;
const BridgeIsa: u8 = 0x01;
const BridgePci: u8 = 0x04;
const SerialBusUsb: u8 = 0x03;
const SerialBusSmbus: u8 = 0x05;
const SerialBusOther: u8 = 0x80;

/// The inventory's name for a PCI class and subclass.
pub fn pci_class_name(class: u8, subclass: u8) -> Name {
    Name::new(match (class, subclass) {
        (ClassStorage, StorageSata) => b"sata",
        (ClassStorage, StorageNvme) => b"nvme",
        (ClassStorage, StorageRaid) => b"raid",
        (ClassStorage, _) => b"storage",
        (ClassNetwork, _) => b"network",
        (ClassDisplay, DisplayVga) => b"vga",
        (ClassDisplay, Display3d) => b"3d",
        (ClassDisplay, _) => b"display",
        (ClassMultimedia, MultimediaHdAudio) => b"hda-audio",
        (ClassMultimedia, _) => b"multimedia",
        (ClassMemory, _) => b"memory",
        (ClassBridge, BridgeHost) => b"host-bridge",
        (ClassBridge, BridgeIsa) => b"isa-bridge",
        (ClassBridge, BridgePci) => b"pci-bridge",
        (ClassBridge, _) => b"bridge",
        (ClassCommunication, _) => b"comm",
        (ClassSystem, _) => b"system",
        (ClassSerialBus, SerialBusUsb) => b"usb",
        (ClassSerialBus, SerialBusSmbus) => b"smbus",
        (ClassSerialBus, SerialBusOther) => b"serial-bus",
        (ClassSerialBus, _) => b"serial",
        (ClassWireless, _) => b"wireless",
        (ClassCrypto, _) => b"crypto",
        (ClassSignal, _) => b"signal",
        (ClassAccelerator, _) => b"accel",
        (ClassInstrumentation, _) => b"instr",
        _ => UnknownClass,
    })
}

/// The PCI Express capability's device/port type field.
const PcieTypeNames: [&[u8]; 11] = [
    b"endpoint",
    b"legacy-endpoint",
    UnknownPcieType,
    UnknownPcieType,
    b"root-port",
    b"upstream",
    b"downstream",
    b"pcie-to-pci",
    b"pci-to-pcie",
    b"rc-endpoint",
    b"rc-event",
];

pub fn pcie_type_name(type_field: u32) -> Name {
    Name::new(
        usize::try_from(type_field)
            .ok()
            .and_then(|index| PcieTypeNames.get(index))
            .copied()
            .unwrap_or(UnknownPcieType),
    )
}

/// Extended capability ids (config space from 0x100) with a name; the rest print as "ext".
const ExtendedCapabilityNames: [(u32, &[u8]); 26] = [
    (0x01, b"aer"),
    (0x02, b"vc"),
    (0x03, b"dsn"),
    (0x04, b"power-budget"),
    (0x05, b"rclink"),
    (0x0b, b"vsec"),
    (0x0d, b"acs"),
    (0x0e, b"ari"),
    (0x0f, b"ats"),
    (0x10, b"sriov"),
    (0x13, b"page-request"),
    (0x15, b"rebar"),
    (0x16, b"dpa"),
    (0x17, b"tph"),
    (0x18, b"ltr"),
    (0x19, b"secondary-pcie"),
    (0x1b, b"pasid"),
    (0x1d, b"dpc"),
    (0x1e, b"l1ss"),
    (0x1f, b"ptm"),
    (0x23, b"dvsec"),
    (0x24, b"vf-rebar"),
    (0x25, b"dlf"),
    (0x26, b"phy-16gt"),
    (0x27, b"lane-margin"),
    (0x2a, b"phy-32gt"),
];

pub fn ext_cap_name(id: u32) -> Name {
    Name::new(
        ExtendedCapabilityNames
            .iter()
            .find(|(known, _)| *known == id)
            .map_or(UnknownExtendedCapability, |(_, name)| name),
    )
}

/// Capability ids of the classic list (config space below 0x100) with a name; the rest print as "cap".
const CapabilityNames: [(u32, &[u8]); 11] = [
    (0x01, b"pm"),
    (0x03, b"vpd"),
    (0x05, b"msi"),
    (0x09, b"vendor"),
    (0x0a, b"debug"),
    (0x0d, b"ssvid"),
    (0x10, b"pcie"),
    (0x11, b"msix"),
    (0x12, b"sata"),
    (0x13, b"af"),
    (0x14, b"ea"),
];

pub fn cap_name(id: u32) -> Name {
    Name::new(
        CapabilityNames
            .iter()
            .find(|(known, _)| *known == id)
            .map_or(UnknownCapability, |(_, name)| name),
    )
}

/// The boot memory map's region types, indexed by type number.
const MemoryTypeNames: [&[u8]; 12] = [
    b"free",
    b"reserved",
    b"acpi-reclaim",
    b"acpi-nvs",
    b"mmio",
    b"unusable",
    b"kernel",
    b"kernel-stack",
    b"boot-data",
    b"framebuffer",
    b"loader-code",
    b"initrd",
];

pub fn memory_type_name(type_number: u32) -> Name {
    Name::new(
        usize::try_from(type_number)
            .ok()
            .and_then(|index| MemoryTypeNames.get(index))
            .copied()
            .unwrap_or(UnknownMemoryType),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn classes_pick_subclass_names_and_fall_back() {
        assert_eq!(pci_class_name(0x01, 0x08).text(), b"nvme");
        assert_eq!(pci_class_name(0x01, 0xff).text(), b"storage");
        assert_eq!(pci_class_name(0x03, 0x00).text(), b"vga");
        assert_eq!(pci_class_name(0x0c, 0x80).text(), b"serial-bus");
        assert_eq!(pci_class_name(0x0c, 0x09).text(), b"serial");
        assert_eq!(pci_class_name(0x99, 0).text(), b"other");
        assert_eq!(pci_class_name(0x09, 0).text(), b"other");
    }

    #[test]
    fn indexed_tables_end_where_the_cpp_switches_did() {
        assert_eq!(pcie_type_name(0).text(), b"endpoint");
        assert_eq!(pcie_type_name(2).text(), b"reserved");
        assert_eq!(pcie_type_name(10).text(), b"rc-event");
        assert_eq!(pcie_type_name(11).text(), b"reserved");
        assert_eq!(pcie_type_name(u32::MAX).text(), b"reserved");
        assert_eq!(memory_type_name(11).text(), b"initrd");
        assert_eq!(memory_type_name(12).text(), b"type?");
        assert_eq!(memory_type_name(u32::MAX).text(), b"type?");
    }

    #[test]
    fn capability_lookups() {
        assert_eq!(ext_cap_name(0x15).text(), b"rebar");
        assert_eq!(ext_cap_name(0x14).text(), b"ext");
        assert_eq!(cap_name(0x11).text(), b"msix");
        assert_eq!(cap_name(0x02).text(), b"cap");
    }

    #[test]
    fn every_name_fits_with_its_terminator() {
        for text in PcieTypeNames.iter().chain(MemoryTypeNames.iter()) {
            assert!(text.len() < NameBytes);
            assert_eq!(Name::new(text).text(), *text);
        }
        for (_, text) in ExtendedCapabilityNames.iter().chain(CapabilityNames.iter()) {
            assert!(text.len() < NameBytes);
            assert_eq!(Name::new(text).text(), *text);
        }
        assert_eq!(Name::new(b"0123456789abcdefgh").text().len(), NameBytes - 1);
    }
}
