//! The short names the hardware inventory prints for PCI classes, PCI Express types, capability ids
//! and memory map types. Each name is a NUL-terminated static string, so C++ can print it as it
//! printed the original literal.
//! Concept: docs/os-concepts/pci-configuration-space.md.
//! Ported from src/kernel/src/hw_inventory_format.h (task #52).
#![forbid(unsafe_code)]

use core::ffi::CStr;

/// The name printed for an id this table does not know.
const UnknownClass: &CStr = c"other";
const UnknownPcieType: &CStr = c"reserved";
const UnknownExtendedCapability: &CStr = c"ext";
const UnknownCapability: &CStr = c"cap";
const UnknownMemoryType: &CStr = c"type?";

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

/// The inventory's name for a PCI class and subclass.
pub fn pci_class_name(class: u8, subclass: u8) -> &'static CStr {
    match (class, subclass) {
        (ClassStorage, 0x06) => c"sata",
        (ClassStorage, 0x08) => c"nvme",
        (ClassStorage, 0x04) => c"raid",
        (ClassStorage, _) => c"storage",
        (ClassNetwork, _) => c"network",
        (ClassDisplay, 0x00) => c"vga",
        (ClassDisplay, 0x02) => c"3d",
        (ClassDisplay, _) => c"display",
        (ClassMultimedia, 0x03) => c"hda-audio",
        (ClassMultimedia, _) => c"multimedia",
        (ClassMemory, _) => c"memory",
        (ClassBridge, 0x00) => c"host-bridge",
        (ClassBridge, 0x01) => c"isa-bridge",
        (ClassBridge, 0x04) => c"pci-bridge",
        (ClassBridge, _) => c"bridge",
        (ClassCommunication, _) => c"comm",
        (ClassSystem, _) => c"system",
        (ClassSerialBus, 0x03) => c"usb",
        (ClassSerialBus, 0x05) => c"smbus",
        (ClassSerialBus, 0x80) => c"serial-bus",
        (ClassSerialBus, _) => c"serial",
        (ClassWireless, _) => c"wireless",
        (ClassCrypto, _) => c"crypto",
        (ClassSignal, _) => c"signal",
        (ClassAccelerator, _) => c"accel",
        (ClassInstrumentation, _) => c"instr",
        _ => UnknownClass,
    }
}

/// The PCI Express capability's device/port type field.
const PcieTypeNames: [&CStr; 11] = [
    c"endpoint",
    c"legacy-endpoint",
    UnknownPcieType,
    UnknownPcieType,
    c"root-port",
    c"upstream",
    c"downstream",
    c"pcie-to-pci",
    c"pci-to-pcie",
    c"rc-endpoint",
    c"rc-event",
];

pub fn pcie_type_name(type_field: u32) -> &'static CStr {
    usize::try_from(type_field)
        .ok()
        .and_then(|index| PcieTypeNames.get(index))
        .copied()
        .unwrap_or(UnknownPcieType)
}

/// Extended capability ids (config space from 0x100) with a name; the rest print as "ext".
const ExtendedCapabilityNames: [(u32, &CStr); 26] = [
    (0x01, c"aer"),
    (0x02, c"vc"),
    (0x03, c"dsn"),
    (0x04, c"power-budget"),
    (0x05, c"rclink"),
    (0x0b, c"vsec"),
    (0x0d, c"acs"),
    (0x0e, c"ari"),
    (0x0f, c"ats"),
    (0x10, c"sriov"),
    (0x13, c"page-request"),
    (0x15, c"rebar"),
    (0x16, c"dpa"),
    (0x17, c"tph"),
    (0x18, c"ltr"),
    (0x19, c"secondary-pcie"),
    (0x1b, c"pasid"),
    (0x1d, c"dpc"),
    (0x1e, c"l1ss"),
    (0x1f, c"ptm"),
    (0x23, c"dvsec"),
    (0x24, c"vf-rebar"),
    (0x25, c"dlf"),
    (0x26, c"phy-16gt"),
    (0x27, c"lane-margin"),
    (0x2a, c"phy-32gt"),
];

pub fn ext_cap_name(id: u32) -> &'static CStr {
    ExtendedCapabilityNames
        .iter()
        .find(|(known, _)| *known == id)
        .map_or(UnknownExtendedCapability, |(_, name)| name)
}

/// Capability ids of the classic list (config space below 0x100) with a name; the rest print as "cap".
const CapabilityNames: [(u32, &CStr); 11] = [
    (0x01, c"pm"),
    (0x03, c"vpd"),
    (0x05, c"msi"),
    (0x09, c"vendor"),
    (0x0a, c"debug"),
    (0x0d, c"ssvid"),
    (0x10, c"pcie"),
    (0x11, c"msix"),
    (0x12, c"sata"),
    (0x13, c"af"),
    (0x14, c"ea"),
];

pub fn cap_name(id: u32) -> &'static CStr {
    CapabilityNames
        .iter()
        .find(|(known, _)| *known == id)
        .map_or(UnknownCapability, |(_, name)| name)
}

/// The boot memory map's region types, indexed by type number.
const MemoryTypeNames: [&CStr; 12] = [
    c"free",
    c"reserved",
    c"acpi-reclaim",
    c"acpi-nvs",
    c"mmio",
    c"unusable",
    c"kernel",
    c"kernel-stack",
    c"boot-data",
    c"framebuffer",
    c"loader-code",
    c"initrd",
];

pub fn memory_type_name(type_number: u32) -> &'static CStr {
    usize::try_from(type_number)
        .ok()
        .and_then(|index| MemoryTypeNames.get(index))
        .copied()
        .unwrap_or(UnknownMemoryType)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn name(c: &'static CStr) -> &'static str {
        c.to_str().unwrap_or("")
    }

    #[test]
    fn classes_pick_subclass_names_and_fall_back() {
        assert_eq!(name(pci_class_name(0x01, 0x08)), "nvme");
        assert_eq!(name(pci_class_name(0x01, 0xff)), "storage");
        assert_eq!(name(pci_class_name(0x03, 0x00)), "vga");
        assert_eq!(name(pci_class_name(0x0c, 0x80)), "serial-bus");
        assert_eq!(name(pci_class_name(0x0c, 0x09)), "serial");
        assert_eq!(name(pci_class_name(0x99, 0)), "other");
        assert_eq!(name(pci_class_name(0x09, 0)), "other");
    }

    #[test]
    fn indexed_tables_end_where_the_cpp_switches_did() {
        assert_eq!(name(pcie_type_name(0)), "endpoint");
        assert_eq!(name(pcie_type_name(2)), "reserved");
        assert_eq!(name(pcie_type_name(10)), "rc-event");
        assert_eq!(name(pcie_type_name(11)), "reserved");
        assert_eq!(name(pcie_type_name(u32::MAX)), "reserved");
        assert_eq!(name(memory_type_name(11)), "initrd");
        assert_eq!(name(memory_type_name(12)), "type?");
        assert_eq!(name(memory_type_name(u32::MAX)), "type?");
    }

    #[test]
    fn capability_lookups() {
        assert_eq!(name(ext_cap_name(0x15)), "rebar");
        assert_eq!(name(ext_cap_name(0x14)), "ext");
        assert_eq!(name(cap_name(0x11)), "msix");
        assert_eq!(name(cap_name(0x02)), "cap");
    }
}
