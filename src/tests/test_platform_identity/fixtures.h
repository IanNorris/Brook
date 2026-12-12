#pragma once
// Platform identity fixtures shared by test_platform_identity and
// test_platform_quirks.
//
// Dell: the XPS 13 9343 as Brook sees it. ACPI OEM ids and the DSDT digest are
// from the FADT/MADT/DSDT dumped on the Dell (28 Nov, BIOS A15; the digest is
// the reviewed DSDT of work/dell-ostp-quirk). PCI is the reviewed 16-function
// inventory (hda_dell_inventory.h). CPU i5-5200U, 06_3D_4. DMI as SMBIOS
// reports it (sys_vendor "Dell Inc.", product "XPS 13 9343").
// RTX: SYNTHETIC until a dmidecode capture exists (PLAN step 1): a Coffee Lake
// desktop (06_9E) with the TU104 at 01:00.0; DMI vendor/product are made up.
// QEMU: q35 + KVM as Brook's dev VMs present it.
#include "platform/identity.h"
#include "hda_dell_inventory.h"
#include <cstring>

namespace fixtures {
using namespace brook;
using namespace brook::platform;

inline void Set(char* out, size_t n, const char* s) {
    std::memset(out, 0, n);
    const size_t len = std::strlen(s);
    std::memcpy(out, s, len < n - 1 ? len : n - 1);
}

inline void Acpi(AcpiTableId& t, const char* oem6, const char* table8, uint32_t revision) {
    t.present = true;
    std::memcpy(t.oemId, oem6, 6); t.oemId[6] = 0;
    std::memcpy(t.oemTableId, table8, 8); t.oemTableId[8] = 0;
    t.oemRevision = revision;
}

inline void AddPci(PlatformIdentity& id, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device,
                   uint8_t revision, uint16_t subVendor, uint16_t subDevice, uint8_t cls, uint8_t sub, uint8_t prog) {
    auto& p = id.pci[id.pciCount++];
    p.bus = bus; p.dev = dev; p.fn = fn; p.vendor = vendor; p.device = device; p.revision = revision;
    p.subVendor = subVendor; p.subDevice = subDevice; p.classCode = cls; p.subclass = sub; p.progIf = prog;
}

inline constexpr uint8_t DellDsdtSha256[32] = {
    0xc2,0xe4,0x4a,0x08,0xeb,0x6f,0xc9,0xd8,0x82,0x29,0xac,0x91,0xf5,0x11,0x6a,0xce,
    0x13,0x38,0x09,0xfe,0xf3,0xe9,0x09,0x0f,0x47,0x87,0xfa,0x1c,0xc1,0xac,0xa5,0x6f,
};

// dmi: whether the loader passed SMBIOS (main-built loader) or not (frozen
// generic loader, the Dell today).
inline PlatformIdentity Dell(bool dmi = false) {
    PlatformIdentity id{};
    id.captured = true;
    if (dmi) {
        id.dmiSource = DmiSource::Loader;
        id.dmi.valid = true; id.dmi.smbiosMajor = 2; id.dmi.smbiosMinor = 8;
        Set(id.dmi.sysVendor, DmiFieldBytes, "Dell Inc.");
        Set(id.dmi.productName, DmiFieldBytes, "XPS 13 9343");
        Set(id.dmi.biosVendor, DmiFieldBytes, "Dell Inc.");
        Set(id.dmi.biosVersion, DmiFieldBytes, "A15");
        Set(id.dmi.boardVendor, DmiFieldBytes, "Dell Inc.");
    }
    Acpi(id.fadt, "DELL  ", "CBX3   ", 0x01072009);
    Acpi(id.dsdt, "DELL  ", "CBX3   ", 0x01072009);
    Acpi(id.madt, "DELL  ", "CBX3   ", 0x01072009);
    id.dsdtHashed = true;
    std::memcpy(id.dsdtSha256, DellDsdtSha256, 32);
    Set(id.cpu.vendor, 13, "GenuineIntel");
    id.cpu.family = 6; id.cpu.model = 0x3d; id.cpu.stepping = 4;
    id.cpu.microcodeKnown = true; id.cpu.microcode = 0x2f;
    id.cpu.arat = true; id.cpu.mwait = true; id.cpu.mwaitSubstates = 0x11142120;
    for (const auto& r : HdaDellPciReferenceEntries) {
        const bool gpu = r.bus == 0 && r.dev == 2 && r.fn == 0;
        AddPci(id, r.bus, r.dev, r.fn, r.vendor, r.device, gpu ? 9 : 3, 0x1028, 0x0665, r.cls, r.sub, r.prog);
    }
    return id;
}

inline PlatformIdentity Rtx(bool dmi = true) {
    PlatformIdentity id{};
    id.captured = true;
    if (dmi) {
        id.dmiSource = DmiSource::Loader;
        id.dmi.valid = true; id.dmi.smbiosMajor = 3; id.dmi.smbiosMinor = 1;
        Set(id.dmi.sysVendor, DmiFieldBytes, "Synthetic Desktop Vendor");
        Set(id.dmi.productName, DmiFieldBytes, "Z370 Synthetic");
        Set(id.dmi.biosVendor, DmiFieldBytes, "American Megatrends Inc.");
        Set(id.dmi.biosVersion, DmiFieldBytes, "1.00");
    }
    Acpi(id.fadt, "ALASKA", "A M I   ", 0x01072009);
    Acpi(id.dsdt, "ALASKA", "A M I   ", 0x01072009);
    Acpi(id.madt, "ALASKA", "A M I   ", 0x01072009);
    Set(id.cpu.vendor, 13, "GenuineIntel");
    id.cpu.family = 6; id.cpu.model = 0x9e; id.cpu.stepping = 0xa;
    id.cpu.microcodeKnown = true; id.cpu.microcode = 0xf4;
    id.cpu.arat = true; id.cpu.mwait = true; id.cpu.mwaitSubstates = 0x11142120;
    AddPci(id, 0, 0, 0, 0x8086, 0x3ec2, 7, 0x1462, 0x7b61, 6, 0, 0);
    AddPci(id, 0, 1, 0, 0x8086, 0x1901, 7, 0x1462, 0x7b61, 6, 4, 0);
    AddPci(id, 0, 0x14, 0, 0x8086, 0xa2af, 0, 0x1462, 0x7b61, 0xc, 3, 0x30);
    AddPci(id, 0, 0x1f, 6, 0x8086, 0x15b8, 0, 0x1462, 0x7b61, 2, 0, 0);
    AddPci(id, 1, 0, 0, 0x10de, 0x1e87, 0xa1, 0x1462, 0x3721, 3, 0, 0);
    AddPci(id, 1, 0, 1, 0x10de, 0x10f8, 0xa1, 0x1462, 0x3721, 4, 3, 0);
    return id;
}

inline PlatformIdentity Qemu() {
    PlatformIdentity id{};
    id.captured = true;
    id.dmiSource = DmiSource::Loader;
    id.dmi.valid = true; id.dmi.smbiosMajor = 3; id.dmi.smbiosMinor = 0;
    Set(id.dmi.sysVendor, DmiFieldBytes, "QEMU");
    Set(id.dmi.productName, DmiFieldBytes, "Standard PC (Q35 + ICH9, 2009)");
    Acpi(id.fadt, "BOCHS ", "BXPC    ", 1);
    Acpi(id.dsdt, "BOCHS ", "BXPC    ", 1);
    Acpi(id.madt, "BOCHS ", "BXPC    ", 1);
    Set(id.cpu.vendor, 13, "GenuineIntel");
    id.cpu.family = 6; id.cpu.model = 0x3d; id.cpu.stepping = 4; // host-passthrough on a Broadwell host
    id.cpu.hypervisor = true;
    Set(id.cpu.hypervisorVendor, 13, "KVMKVMKVM");
    AddPci(id, 0, 0, 0, 0x8086, 0x29c0, 0, 0x1af4, 0x1100, 6, 0, 0);
    AddPci(id, 0, 1, 0, 0x1234, 0x1111, 2, 0x1af4, 0x1100, 3, 0, 0);
    AddPci(id, 0, 2, 0, 0x1af4, 0x1001, 0, 0x1af4, 0x0002, 1, 0, 0);
    return id;
}

} // namespace fixtures
