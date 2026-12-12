// Platform identity (platform/identity.h): named predicates against the Dell,
// RTX and QEMU fixtures, CPU signature decode, /proc formatting, and the
// boot-protocol SMBIOS handoff bit and layout.
#include "fixtures.h"
#include "boot_protocol/boot_protocol.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

using namespace brook;
using namespace brook::platform;

static void Set(char (&out)[DmiFieldBytes], const char* s) { fixtures::Set(out, sizeof(out), s); }

static void TestPredicates() {
    // Dell without SMBIOS (frozen generic loader): ACPI identity.
    auto dell = fixtures::Dell(false);
    assert(DellXps9343(dell) == MatchSource::Acpi);
    assert(BdwGt2Dell(dell) == MatchSource::Pci);
    assert(LynxPointLpXhci(dell) == MatchSource::Pci);
    assert(Tu104(dell) == MatchSource::None);
    // With SMBIOS from a main-built loader: DMI wins.
    auto dellDmi = fixtures::Dell(true);
    assert(DellXps9343(dellDmi) == MatchSource::Dmi);
    // A different Dell product with the same OEM ids: DMI is authoritative.
    Set(dellDmi.dmi.productName, "XPS 13 9350");
    assert(DellXps9343(dellDmi) == MatchSource::None);
    // No DMI, ACPI ids changed: the exact GPU tuple still identifies the board.
    auto noAcpi = fixtures::Dell(false);
    noAcpi.dsdt = {};
    assert(DellXps9343(noAcpi) == MatchSource::Pci);
    // A GPU revision or subsystem change is a different board.
    auto otherRev = fixtures::Dell(false);
    for (uint32_t i = 0; i < otherRev.pciCount; ++i)
        if (otherRev.pci[i].device == 0x1616) otherRev.pci[i].revision = 8;
    assert(BdwGt2Dell(otherRev) == MatchSource::None);
    otherRev.dsdt = {};
    assert(DellXps9343(otherRev) == MatchSource::None);

    auto rtx = fixtures::Rtx();
    assert(DellXps9343(rtx) == MatchSource::None);
    assert(BdwGt2Dell(rtx) == MatchSource::None);
    assert(LynxPointLpXhci(rtx) == MatchSource::None);
    assert(Tu104(rtx) == MatchSource::Pci);
    // The TU104's audio function (class 4) alone is not the GPU.
    auto audioOnly = fixtures::Rtx();
    for (uint32_t i = 0; i < audioOnly.pciCount; ++i)
        if (audioOnly.pci[i].device == 0x1e87) audioOnly.pci[i].classCode = 4;
    assert(Tu104(audioOnly) == MatchSource::None);

    auto qemu = fixtures::Qemu();
    assert(DellXps9343(qemu) == MatchSource::None && BdwGt2Dell(qemu) == MatchSource::None &&
           Tu104(qemu) == MatchSource::None && LynxPointLpXhci(qemu) == MatchSource::None);

    PlatformIdentity empty{};
    assert(DellXps9343(empty) == MatchSource::None && Tu104(empty) == MatchSource::None);
}

static void TestPciHelpers() {
    auto dell = fixtures::Dell();
    assert(PciPresent(dell, 0x8086, 0x9cb1) && !PciPresent(dell, 0x10de, 0x1e87));
    assert(PciExact(dell, 0x8086, 0x1616, 9, 0x1028, 0x0665));
    assert(PciExact(dell, 0x8086, 0x1616, -1, 0x1028, 0x0665));
    assert(!PciExact(dell, 0x8086, 0x1616, 8, 0x1028, 0x0665));
    assert(!PciExact(dell, 0x8086, 0x1616, 9, 0x1028, 0x0666));
    assert(PciFind(dell, 0x14e4, 0x43b1) && PciFind(dell, 0x14e4, 0x43b1)->bus == 2);
    // Raw tuple helpers used by drivers on their own inventory entries.
    static_assert(BdwGt2DellIds(0x8086, 0x1616, 9, 0x1028, 0x0665));
    static_assert(!BdwGt2DellIds(0x8086, 0x1616, 9, 0x1028, 0x0664));
    static_assert(BdwGt2DellBoardIds(0x8086, 0x1616, 0x1028, 0x0665));
    static_assert(Tu104Ids(0x10de, 0x1e87) && !Tu104Ids(0x10de, 0x1e84));
    static_assert(LynxPointLpXhciIds(0x8086, 0x9cb1) && !LynxPointLpXhciIds(0x8086, 0x9c31));
    // Step 3 call-site tuples (intel_vtd_observe, display_power, dell_i2c_probe, hda_observe).
    static_assert(LynxPointLpLpcIds(0x8086, 0x9cc3) && !LynxPointLpLpcIds(0x8086, 0x9cc1));
    static_assert(BdwHostBridgeDellIds(0x8086, 0x1604, 9, 0x1028, 0x0665));
    static_assert(!BdwHostBridgeDellIds(0x8086, 0x1604, 8, 0x1028, 0x0665));
    static_assert(!BdwHostBridgeDellIds(0x8086, 0x1616, 9, 0x1028, 0x0665));
    static_assert(Xps9343SubsystemDword == 0x06651028);
    static_assert(PciIdDword(IntelVendor, LynxPointLpHdaDevice) == 0x9ca08086);
    static_assert(PciIdDword(NvidiaVendor, Tu104Device) == 0x1e8710de);
    static_assert(BdwGt2Device == 0x1616 && BdwGt2DellRevision == 9);
    // The device ids agree with the real Dell PCI inventory fixture (the
    // fixture carries revision and subsystem ids only for the GPU).
    {
        const auto dell = fixtures::Dell(false);
        bool bridge = false, lpc = false, hda = false;
        for (uint32_t i = 0; i < dell.pciCount; ++i) {
            const auto& q = dell.pci[i];
            if (q.bus == 0 && q.dev == 0 && q.fn == 0 && q.vendor == IntelVendor && q.device == BdwHostBridgeDevice)
                bridge = true;
            if (q.bus == 0 && q.dev == 31 && q.fn == 0 && LynxPointLpLpcIds(q.vendor, q.device)) lpc = true;
            if (q.vendor == IntelVendor && q.device == LynxPointLpHdaDevice) hda = true;
        }
        assert(bridge && lpc && hda);
    }
}

static void TestAcpiOem() {
    AcpiTableId t{};
    fixtures::Acpi(t, "DELL  ", "CBX3   ", 1);
    assert(AcpiOemIs(t, "DELL", "CBX3") && AcpiOemIs(t, "DELL", nullptr));
    assert(!AcpiOemIs(t, "DEL", "CBX3") && !AcpiOemIs(t, "DELL", "CBX"));
    // NUL-padded table ids (the Dell's are "CBX3   \0").
    fixtures::Acpi(t, "DELL\0\0", "CBX3\0\0\0\0", 1);
    assert(AcpiOemIs(t, "DELL", "CBX3"));
    AcpiTableId absent{};
    assert(!AcpiOemIs(absent, "DELL", nullptr));
}

static void TestCpuSignature() {
    uint16_t family = 0; uint8_t model = 0, stepping = 0;
    DecodeCpuSignature(0x000306d4, family, model, stepping); // i5-5200U
    assert(family == 6 && model == 0x3d && stepping == 4);
    DecodeCpuSignature(0x000906ea, family, model, stepping); // Coffee Lake
    assert(family == 6 && model == 0x9e && stepping == 0xa);
    DecodeCpuSignature(0x00a20f12, family, model, stepping); // Zen 3: family 0xf + 0xa
    assert(family == 0x19 && model == 0x21 && stepping == 2);
    DecodeCpuSignature(0x00000543, family, model, stepping); // Pentium: no extended model
    assert(family == 5 && model == 4 && stepping == 3);
}

static void TestFormat() {
    char buf[8192];
    const auto dell = fixtures::Dell(false);
    uint32_t n = FormatIdentity(dell, buf, sizeof(buf));
    assert(n == strlen(buf));
    std::string s(buf);
    assert(s.find("dmi.source=none\n") != std::string::npos);
    assert(s.find("acpi.dsdt=DELL/CBX3 rev 0x01072009\n") != std::string::npos);
    assert(s.find("acpi.dsdt_sha256=c2e44a08eb6fc9d88229ac91f5116ace133809fef3e9090f4787fa1cc1aca56f\n") != std::string::npos);
    assert(s.find("cpu.signature=06_3d_4\n") != std::string::npos);
    assert(s.find("cpu.microcode=0x2f\n") != std::string::npos);
    assert(s.find("hypervisor=none\n") != std::string::npos);
    assert(s.find("pci=00:02.0 8086:1616 rev 09 sub 1028:0665 class 03.00.00\n") != std::string::npos);
    assert(s.find("match.dell_xps_9343=acpi\n") != std::string::npos);
    assert(s.find("match.bdw_gt2_dell=pci\n") != std::string::npos);
    assert(s.find("match.tu104=none\n") != std::string::npos);

    n = FormatIdentitySummary(dell, buf, sizeof(buf));
    assert(!strcmp(buf, "platform: dmi(none); acpi DELL/CBX3 dsdt=c2e44a08..; cpu GenuineIntel 06_3d_4 ucode 0x2f; "
                        "hv none; pci 16"));
    n = FormatIdentitySummary(fixtures::Dell(true), buf, sizeof(buf));
    assert(!strncmp(buf, "platform: dmi(loader) 'Dell Inc.'/'XPS 13 9343' bios A15; acpi DELL/CBX3", 72));
    FormatIdentitySummary(fixtures::Qemu(), buf, sizeof(buf));
    assert(strstr(buf, "; hv KVMKVMKVM; "));

    // A tiny buffer truncates without overrunning and stays terminated.
    char small[16];
    memset(small, 'x', sizeof(small));
    n = FormatIdentity(dell, small, sizeof(small));
    assert(n == 15 && small[15] == 0);
}

static void TestBootProtocol() {
    // Every handoff flag is a single, distinct bit, except the documented
    // shared bit 12 (FeatureSafe on stick handoffs, InstallPolicy on generic).
    const uint32_t bits[] = {BootTimingValid, BootTimingWaitRan, BootTimingWaitKey, BootTimingRecovery,
                             BootTimingGuardSlot, BootTimingGuardEmergency, BootTimingBootStick, BootTimingHeadless,
                             BootTimingFeatureFiles, BootTimingTrialKeep, BootTimingCatalog, BootTimingInstallVolumes,
                             BootTimingInstallPolicy, BootTimingInstallAccess, BootTimingInstallStorage,
                             BootTimingInstallRecoveryLog, BootTimingVerifiedKernel, BootTimingVolumeKeyReserved,
                             BootTimingSmbios};
    uint32_t seen = 0;
    for (uint32_t b : bits) {
        assert(b && !(b & (b - 1)));
        assert(!(seen & b));
        seen |= b;
    }
    assert(BootTimingFeatureSafe == BootTimingInstallPolicy);
    static_assert(BootTimingVolumeKeyReserved == 1u << 17 && BootTimingSmbios == 1u << 18);
    // The SMBIOS record is appended after every older extension.
    static_assert(offsetof(BootProtocol, smbios) > offsetof(BootProtocol, verifiedKernel));
    static_assert(offsetof(BootProtocol, smbios) >= offsetof(BootProtocol, verifiedKernel) + sizeof(BootVerifiedKernel));
    static_assert(BootProtocolV5Size == 152);

    static BootProtocol p{};
    p.magic = BootProtocolMagic; p.version = 5; p.extensions = BootExtensionTimingMagic;
    assert(!BootHasSmbios(&p));
    p.timing.flags = BootTimingValid | BootTimingSmbios;
    assert(!BootHasSmbios(&p));                      // no address
    p.smbios.entryPhysical = 0x7b9e0000; p.smbios.major = 3;
    assert(BootHasSmbios(&p));
    p.smbios.major = 4;
    assert(!BootHasSmbios(&p));                      // unknown entry kind
    p.smbios.major = 2; p.smbios.reserved = 1;
    assert(!BootHasSmbios(&p));                      // reserved must be zero
    p.smbios.reserved = 0;
    p.timing.flags = BootTimingValid;
    assert(!BootHasSmbios(&p));                      // flag absent: field ignored
    p.extensions = 0; p.timing.flags = BootTimingValid | BootTimingSmbios;
    assert(!BootHasSmbios(&p));                      // older loader: no timing block
    assert(!BootHasSmbios(nullptr));
}

int main() {
    TestPredicates();
    TestPciHelpers();
    TestAcpiOem();
    TestCpuSignature();
    TestFormat();
    TestBootProtocol();
    puts("test_platform_identity: ok");
}
