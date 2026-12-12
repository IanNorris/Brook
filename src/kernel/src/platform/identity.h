#pragma once
// platform/identity.h -- read-only platform identity: DMI (SMBIOS), ACPI OEM
// ids and the DSDT digest, CPU signature and the PCI device list. Captured
// once at boot (identity.cpp) after the PCI scan and before any observer or
// module touches a device. Quirks (platform/quirks.h) and vendor code match on
// it instead of compile-time machine gates.
//
// Everything in this header is pure (no hardware access) and host-tested in
// src/tests/test_platform_identity.
#include <stddef.h>
#include <stdint.h>
#include "smbios_dmi.h"

namespace brook::platform {

// How a platform predicate or quirk matched, for logs and /proc.
enum class MatchSource : uint8_t { None, Dmi, Acpi, Pci, Cpu };
inline const char* MatchSourceName(MatchSource s) {
    switch (s) {
    case MatchSource::None: return "none";
    case MatchSource::Dmi: return "dmi";
    case MatchSource::Acpi: return "acpi";
    case MatchSource::Pci: return "pci";
    case MatchSource::Cpu: return "cpu";
    }
    return "invalid";
}

// Where the DMI fields came from: the loader's SMBIOS handoff (bit 18), a scan
// of the legacy BIOS segment, or nowhere (the frozen generic Dell loader).
enum class DmiSource : uint8_t { None, Loader, Legacy };
inline const char* DmiSourceName(DmiSource s) {
    return s == DmiSource::Loader ? "loader" : s == DmiSource::Legacy ? "legacy" : "none";
}

struct AcpiTableId {
    bool present = false;
    char oemId[7]{};       // 6 bytes, NUL-terminated, trailing blanks kept
    char oemTableId[9]{};  // 8 bytes, NUL-terminated
    uint32_t oemRevision = 0;
};

struct CpuIdentity {
    char vendor[13]{};
    uint16_t family = 0;   // display family (base + extended)
    uint8_t model = 0;     // display model (with the extended model)
    uint8_t stepping = 0;
    bool microcodeKnown = false;
    uint32_t microcode = 0;
    bool arat = false;           // CPUID.06H:EAX[2], APIC timer always running
    bool mwait = false;          // CPUID.01H:ECX[3]
    uint32_t mwaitSubstates = 0; // CPUID.05H:EDX, C-state substates
    bool hypervisor = false;     // CPUID.01H:ECX[31]
    char hypervisorVendor[13]{};
};

struct PciIdentity {
    uint8_t bus = 0, dev = 0, fn = 0;
    uint16_t vendor = 0, device = 0;
    uint8_t revision = 0;
    uint16_t subVendor = 0, subDevice = 0;
    uint8_t classCode = 0, subclass = 0, progIf = 0;
};

constexpr uint32_t PlatformPciMax = 96;

struct PlatformIdentity {
    bool captured = false;
    DmiSource dmiSource = DmiSource::None;
    DmiInfo dmi{};
    AcpiTableId fadt{}, dsdt{}, madt{};
    bool dsdtHashed = false;
    uint8_t dsdtSha256[32]{};
    CpuIdentity cpu{};
    uint32_t pciCount = 0;
    bool pciTruncated = false;
    PciIdentity pci[PlatformPciMax]{};
};

namespace identity_detail {
inline bool StrEq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { ++a; ++b; }
    return !*a && !*b;
}
// ACPI OEM fields are blank- or NUL-padded: compare the trimmed value.
inline bool OemFieldIs(const char* field, size_t width, const char* expected) {
    size_t n = 0;
    while (n < width && field[n]) ++n;
    while (n && field[n - 1] == ' ') --n;
    size_t i = 0;
    for (; i < n; ++i) if (!expected[i] || field[i] != expected[i]) return false;
    return !expected[i];
}
} // namespace identity_detail

inline bool AcpiOemIs(const AcpiTableId& table, const char* oemId, const char* oemTableId) {
    return table.present && identity_detail::OemFieldIs(table.oemId, 6, oemId) &&
           (!oemTableId || identity_detail::OemFieldIs(table.oemTableId, 8, oemTableId));
}

inline const PciIdentity* PciFind(const PlatformIdentity& id, uint16_t vendor, uint16_t device) {
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i)
        if (id.pci[i].vendor == vendor && id.pci[i].device == device) return &id.pci[i];
    return nullptr;
}
inline bool PciPresent(const PlatformIdentity& id, uint16_t vendor, uint16_t device) {
    return PciFind(id, vendor, device) != nullptr;
}
// revision < 0 matches any revision.
inline bool PciExact(const PlatformIdentity& id, uint16_t vendor, uint16_t device, int16_t revision,
                     uint16_t subVendor, uint16_t subDevice) {
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i) {
        const auto& p = id.pci[i];
        if (p.vendor == vendor && p.device == device && (revision < 0 || p.revision == uint8_t(revision)) &&
            p.subVendor == subVendor && p.subDevice == subDevice)
            return true;
    }
    return false;
}

// ---- named hardware tuples ---------------------------------------------
// The exact identities Brook's hardware-specific code was written against.
// Call sites use these instead of inline vendor/device constants.

// Dell XPS 13 9343 Broadwell GT2 iGPU: 00:02.0 8086:1616 rev 9, 1028:0665.
constexpr uint16_t BdwGt2Vendor = 0x8086, BdwGt2Device = 0x1616;
constexpr uint8_t BdwGt2DellRevision = 9;
constexpr uint16_t DellSubVendor = 0x1028, Xps9343SubDevice = 0x0665;
constexpr bool BdwGt2DellIds(uint16_t vendor, uint16_t device, uint8_t revision, uint16_t subVendor,
                             uint16_t subDevice) {
    return vendor == BdwGt2Vendor && device == BdwGt2Device && revision == BdwGt2DellRevision &&
           subVendor == DellSubVendor && subDevice == Xps9343SubDevice;
}
// The same GPU, any revision (callers that also check class and header).
constexpr bool BdwGt2DellBoardIds(uint16_t vendor, uint16_t device, uint16_t subVendor, uint16_t subDevice) {
    return vendor == BdwGt2Vendor && device == BdwGt2Device && subVendor == DellSubVendor &&
           subDevice == Xps9343SubDevice;
}
// NVIDIA TU104 (RTX 2080 desktop): 10de:1e87.
constexpr uint16_t NvidiaVendor = 0x10de, Tu104Device = 0x1e87;
constexpr bool Tu104Ids(uint16_t vendor, uint16_t device) { return vendor == NvidiaVendor && device == Tu104Device; }
// Lynx Point-LP xHCI (the Dell's USB controller): 8086:9cb1.
constexpr uint16_t IntelVendor = 0x8086, LynxPointLpXhciDevice = 0x9cb1;
constexpr bool LynxPointLpXhciIds(uint16_t vendor, uint16_t device) {
    return vendor == IntelVendor && device == LynxPointLpXhciDevice;
}

// ---- named platform predicates -----------------------------------------

inline MatchSource BdwGt2Dell(const PlatformIdentity& id) {
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i) {
        const auto& p = id.pci[i];
        if (p.bus == 0 && p.dev == 2 && p.fn == 0 && BdwGt2DellIds(p.vendor, p.device, p.revision, p.subVendor, p.subDevice))
            return MatchSource::Pci;
    }
    return MatchSource::None;
}
inline MatchSource Tu104(const PlatformIdentity& id) {
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i)
        if (Tu104Ids(id.pci[i].vendor, id.pci[i].device) && id.pci[i].classCode == 3) return MatchSource::Pci;
    return MatchSource::None;
}
inline MatchSource LynxPointLpXhci(const PlatformIdentity& id) {
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i)
        if (LynxPointLpXhciIds(id.pci[i].vendor, id.pci[i].device)) return MatchSource::Pci;
    return MatchSource::None;
}
// The Dell XPS 13 9343: DMI when present, else its ACPI OEM ids (the frozen
// generic loader passes no SMBIOS), else the exact board GPU tuple.
inline MatchSource DellXps9343(const PlatformIdentity& id) {
    if (id.dmi.valid)
        return DmiFieldIs(id.dmi.sysVendor, "Dell Inc.") && DmiFieldIs(id.dmi.productName, "XPS 13 9343")
            ? MatchSource::Dmi : MatchSource::None;
    if (AcpiOemIs(id.dsdt, "DELL", "CBX3") && AcpiOemIs(id.fadt, "DELL", "CBX3")) return MatchSource::Acpi;
    return BdwGt2Dell(id);
}

// ---- formatting ---------------------------------------------------------

struct TextOut {
    char* out;
    uint32_t capacity;
    uint32_t size = 0;
    void put(char c) { if (out && size + 1 < capacity) { out[size++] = c; out[size] = 0; } }
    void str(const char* s) { while (s && *s) put(*s++); }
    void dec(uint64_t v) { char t[24]; int n = 0; do { t[n++] = char('0' + v % 10); v /= 10; } while (v); while (n) put(t[--n]); }
    void hex(uint64_t v, int digits) {
        static constexpr char h[] = "0123456789abcdef";
        for (int i = digits - 1; i >= 0; --i) put(h[(v >> (i * 4)) & 15]);
    }
    void hexMin(uint64_t v) { int digits = 1; while (digits < 16 && (v >> (digits * 4))) ++digits; hex(v, digits); }
    void hexBytes(const uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; ++i) hex(p[i], 2); }
    // Trimmed fixed-width OEM field.
    void oem(const char* field, size_t width) {
        size_t n = 0;
        while (n < width && field[n]) ++n;
        while (n && field[n - 1] == ' ') --n;
        for (size_t i = 0; i < n; ++i) put(field[i]);
    }
};

inline void FormatCpuSignature(TextOut& t, const CpuIdentity& c) {
    t.hex(c.family, 2); t.put('_'); t.hex(c.model, 2); t.put('_'); t.hex(c.stepping, 1);
}

// One log line, e.g.
// platform: dmi(loader) 'Dell Inc.'/'XPS 13 9343' bios A15; acpi DELL/CBX3 dsdt=c2e44a08..; cpu GenuineIntel 06_3d_4 ucode 0x2f; hv none; pci 21
inline uint32_t FormatIdentitySummary(const PlatformIdentity& id, char* out, uint32_t capacity) {
    TextOut t{out, capacity};
    if (out && capacity) out[0] = 0;
    t.str("platform: dmi("); t.str(DmiSourceName(id.dmiSource)); t.put(')');
    if (id.dmi.valid) {
        t.str(" '"); t.str(id.dmi.sysVendor); t.str("'/'"); t.str(id.dmi.productName); t.str("' bios ");
        t.str(id.dmi.biosVersion[0] ? id.dmi.biosVersion : "?");
    }
    t.str("; acpi ");
    if (id.dsdt.present) { t.oem(id.dsdt.oemId, 6); t.put('/'); t.oem(id.dsdt.oemTableId, 8); }
    else t.str("none");
    if (id.dsdtHashed) { t.str(" dsdt="); t.hexBytes(id.dsdtSha256, 4); t.str(".."); }
    t.str("; cpu "); t.str(id.cpu.vendor[0] ? id.cpu.vendor : "?"); t.put(' '); FormatCpuSignature(t, id.cpu);
    if (id.cpu.microcodeKnown) { t.str(" ucode 0x"); t.hexMin(id.cpu.microcode); }
    t.str("; hv ");
    t.str(id.cpu.hypervisor ? (id.cpu.hypervisorVendor[0] ? id.cpu.hypervisorVendor : "unknown") : "none");
    t.str("; pci "); t.dec(id.pciCount); if (id.pciTruncated) t.put('+');
    return t.size;
}

// /proc/brook_platform: one key=value per line.
inline uint32_t FormatIdentity(const PlatformIdentity& id, char* out, uint32_t capacity) {
    TextOut t{out, capacity};
    if (out && capacity) out[0] = 0;
    auto kv = [&](const char* key, const char* value) { t.str(key); t.put('='); t.str(value); t.put('\n'); };
    t.str("captured="); t.dec(id.captured ? 1 : 0); t.put('\n');
    kv("dmi.source", DmiSourceName(id.dmiSource));
    if (id.dmi.valid) {
        t.str("dmi.smbios="); t.dec(id.dmi.smbiosMajor); t.put('.'); t.dec(id.dmi.smbiosMinor); t.put('\n');
        kv("dmi.sys_vendor", id.dmi.sysVendor);
        kv("dmi.product", id.dmi.productName);
        kv("dmi.product_version", id.dmi.productVersion);
        kv("dmi.bios_vendor", id.dmi.biosVendor);
        kv("dmi.bios_version", id.dmi.biosVersion);
        kv("dmi.bios_date", id.dmi.biosDate);
        kv("dmi.board_vendor", id.dmi.boardVendor);
        kv("dmi.board", id.dmi.boardName);
    }
    auto acpi = [&](const char* key, const AcpiTableId& table) {
        t.str(key); t.put('=');
        if (table.present) {
            t.oem(table.oemId, 6); t.put('/'); t.oem(table.oemTableId, 8);
            t.str(" rev 0x"); t.hex(table.oemRevision, 8);
        } else t.str("none");
        t.put('\n');
    };
    acpi("acpi.fadt", id.fadt);
    acpi("acpi.dsdt", id.dsdt);
    acpi("acpi.madt", id.madt);
    if (id.dsdtHashed) { t.str("acpi.dsdt_sha256="); t.hexBytes(id.dsdtSha256, 32); t.put('\n'); }
    kv("cpu.vendor", id.cpu.vendor);
    t.str("cpu.signature="); FormatCpuSignature(t, id.cpu); t.put('\n');
    if (id.cpu.microcodeKnown) { t.str("cpu.microcode=0x"); t.hexMin(id.cpu.microcode); t.put('\n'); }
    t.str("cpu.arat="); t.dec(id.cpu.arat); t.put('\n');
    t.str("cpu.mwait="); t.dec(id.cpu.mwait); t.put('\n');
    t.str("cpu.mwait_substates=0x"); t.hex(id.cpu.mwaitSubstates, 8); t.put('\n');
    kv("hypervisor", id.cpu.hypervisor ? (id.cpu.hypervisorVendor[0] ? id.cpu.hypervisorVendor : "unknown") : "none");
    t.str("pci.count="); t.dec(id.pciCount); if (id.pciTruncated) t.str(" (truncated)"); t.put('\n');
    for (uint32_t i = 0; i < id.pciCount && i < PlatformPciMax; ++i) {
        const auto& p = id.pci[i];
        t.str("pci="); t.hex(p.bus, 2); t.put(':'); t.hex(p.dev, 2); t.put('.'); t.hex(p.fn, 1);
        t.put(' '); t.hex(p.vendor, 4); t.put(':'); t.hex(p.device, 4);
        t.str(" rev "); t.hex(p.revision, 2);
        t.str(" sub "); t.hex(p.subVendor, 4); t.put(':'); t.hex(p.subDevice, 4);
        t.str(" class "); t.hex(p.classCode, 2); t.put('.'); t.hex(p.subclass, 2); t.put('.'); t.hex(p.progIf, 2);
        t.put('\n');
    }
    kv("match.dell_xps_9343", MatchSourceName(DellXps9343(id)));
    kv("match.bdw_gt2_dell", MatchSourceName(BdwGt2Dell(id)));
    kv("match.tu104", MatchSourceName(Tu104(id)));
    kv("match.lynx_point_lp_xhci", MatchSourceName(LynxPointLpXhci(id)));
    return t.size;
}

// Decode CPUID leaf 1 EAX into the display family/model/stepping.
constexpr void DecodeCpuSignature(uint32_t eax, uint16_t& family, uint8_t& model, uint8_t& stepping) {
    const uint32_t base = (eax >> 8) & 0xf, ext = (eax >> 20) & 0xff;
    const uint32_t lowModel = (eax >> 4) & 0xf, extModel = (eax >> 16) & 0xf;
    family = uint16_t(base == 0xf ? base + ext : base);
    model = uint8_t((base == 0x6 || base == 0xf) ? (extModel << 4) | lowModel : lowModel);
    stepping = uint8_t(eax & 0xf);
}

// Kernel-only accessors (identity.cpp).
#if !defined(BROOK_HOST_TEST)
const PlatformIdentity& Identity();
#endif

} // namespace brook::platform

namespace brook {
struct BootProtocol;
// Remember the loader's SMBIOS handoff (call right after the boot protocol is
// validated, before the handoff memory may be reused).
void PlatformIdentityCaptureHandoff(const BootProtocol* boot);
// Capture DMI, ACPI ids, CPU and PCI (after AcpiInit and the PCI scan) and log
// one summary line. Idempotent.
void PlatformIdentityCapture(const BootProtocol* boot);
// /proc/brook_platform text and the bridge reply source.
uint32_t PlatformIdentityFormat(char* out, uint32_t capacity);
} // namespace brook
