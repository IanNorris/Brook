// platform/identity.cpp -- capture the read-only platform identity once at
// boot (model and predicates: identity.h). Reads only firmware tables and the
// PCI inventory the boot scan already took; never touches device registers.
#include "identity.h"
#include "../acpi.h"
#include "../acpi_tables.h"
#include "../cpu.h"
#include "../klog.h"
#include "serial.h"
#include "../memory/heap.h"
#include "../memory/virtual_memory.h"
#include "../pci.h"
#include "../kernel_constinit.h"
#include "../../../shared/boot_protocol/boot_protocol.h"
#include "../../../shared/update/payload.h"

namespace brook {
namespace {

BROOK_CONSTINIT platform::PlatformIdentity g_identity{};
BROOK_CONSTINIT BootSmbios g_handoffSmbios{};
bool g_handoffSmbiosValid = false;

// ---- firmware memory (ported from work/dell-ostp-quirk) -----------------

constexpr uint64_t LegacyBase = 0xf0000, LegacyEnd = 0x100000;

bool PageIdentityMapped(uint64_t page) {
    KernelAliasMapping identity{}, direct{};
    return VmmInspectKernelAliases(page, identity, direct) && identity.present && identity.physical == page;
}

// Firmware tables only: the range must lie in the legacy BIOS segment or in
// firmware-owned map entries (never RAM the kernel may own, never MMIO), and
// every page must be identity-mapped.
bool FirmwareReadable(const BootProtocol* boot, uint64_t address, uint64_t bytes) {
    if (!bytes || address >= (4ull << 30) || bytes > (4ull << 30) - address) return false;
    const uint64_t end = address + bytes;
    for (uint64_t page = address & ~4095ull; page < end; page += 4096) {
        bool ok = page >= LegacyBase && page < LegacyEnd;
        for (uint32_t i = 0; !ok && boot && boot->memoryMap && i < boot->memoryMapCount && i < 4096; ++i) {
            const auto& d = boot->memoryMap[i];
            if (page < d.physicalStart || page - d.physicalStart >= d.pageCount * 4096) continue;
            ok = d.type == MemoryType::Reserved || d.type == MemoryType::AcpiReclaimable || d.type == MemoryType::AcpiNvs;
            break;
        }
        if (!ok || !PageIdentityMapped(page)) return false;
    }
    return true;
}

bool FirmwareCopy(const BootProtocol* boot, uint64_t address, void* out, uint32_t bytes) {
    if (!FirmwareReadable(boot, address, bytes)) return false;
    __builtin_memcpy(out, reinterpret_cast<const void*>(address), bytes);
    return true;
}

bool ParseTableAt(const BootProtocol* boot, const SmbiosEntry& entry, DmiInfo& dmi) {
    const uint32_t bytes = entry.tableBytes > SmbiosTableMaxBytes ? SmbiosTableMaxBytes : entry.tableBytes;
    auto* table = static_cast<uint8_t*>(kmalloc(bytes));
    if (!table) return false;
    const bool ok = FirmwareCopy(boot, entry.tableAddress, table, bytes) &&
        SmbiosParseTable(table, bytes, entry.is64 ? 0 : entry.structureCount, dmi);
    kfree(table);
    if (ok) { dmi.smbiosMajor = entry.major; dmi.smbiosMinor = entry.minor; }
    return ok;
}

void ReadDmi(const BootProtocol* boot, platform::PlatformIdentity& id) {
    id.dmi = {};
    id.dmiSource = platform::DmiSource::None;
    uint8_t ep[0x20]{};
    SmbiosEntry entry{};
    if (g_handoffSmbiosValid) {
        const uint32_t n = g_handoffSmbios.major == 3 ? 0x18 : 0x1f;
        if (FirmwareCopy(boot, g_handoffSmbios.entryPhysical, ep, n) && SmbiosParseEntry(ep, n, entry) &&
            ParseTableAt(boot, entry, id.dmi)) {
            id.dmiSource = platform::DmiSource::Loader;
            return;
        }
        SerialPrintf("platform: loader SMBIOS entry at 0x%lx rejected\n", (unsigned long)g_handoffSmbios.entryPhysical);
        id.dmi = {};
    }
    // Legacy scan: anchors on 16-byte boundaries in 0xF0000-0xFFFFF, 3.0 first.
    if (!FirmwareReadable(boot, LegacyBase, LegacyEnd - LegacyBase)) return;
    for (int pass = 0; pass < 2; ++pass) {
        for (uint64_t a = LegacyBase; a + 0x20 <= LegacyEnd; a += 16) {
            const auto* p = reinterpret_cast<const uint8_t*>(a);
            if (p[0] != '_' || p[1] != 'S' || p[2] != 'M' || p[3] != (pass == 0 ? '3' : '_')) continue;
            __builtin_memcpy(ep, p, 0x20);
            if (SmbiosParseEntry(ep, 0x20, entry) && ParseTableAt(boot, entry, id.dmi)) {
                id.dmiSource = platform::DmiSource::Legacy;
                return;
            }
            id.dmi = {};
        }
    }
}

// ---- ACPI ---------------------------------------------------------------

void CopyAcpiId(const AcpiSdtHeader& h, platform::AcpiTableId& out) {
    out.present = true;
    __builtin_memcpy(out.oemId, h.oemId, 6);
    out.oemId[6] = 0;
    __builtin_memcpy(out.oemTableId, h.oemTableId, 8);
    out.oemTableId[8] = 0;
    out.oemRevision = h.oemRevision;
}

bool SignatureIs(const AcpiSdtHeader& h, const char* s) {
    return h.signature[0] == s[0] && h.signature[1] == s[1] && h.signature[2] == s[2] && h.signature[3] == s[3];
}

void ReadAcpi(platform::PlatformIdentity& id) {
    const uint32_t count = AcpiInventoryCount();
    AcpiSdtHeader h{};
    if (count && AcpiInventoryHeader(0, h)) CopyAcpiId(h, id.dsdt);
    for (uint32_t i = 1; i < count && i < 256; ++i) {
        if (!AcpiInventoryHeader(i, h)) continue;
        if (SignatureIs(h, "FACP") && !id.fadt.present) CopyAcpiId(h, id.fadt);
        else if (SignatureIs(h, "APIC") && !id.madt.present) CopyAcpiId(h, id.madt);
    }
    // DSDT digest (AcpiInventoryRead copies at most 512 bytes at a time).
    if (!id.dsdt.present) return;
    BrookSha256 hash;
    BrookShaInit(&hash);
    uint8_t chunk[512];
    uint32_t length = 0;
    for (uint32_t offset = 0;;) {
        AcpiSdtHeader current{};
        if (!AcpiInventoryRead(0, offset, nullptr, 0, current) || current.length < 36 || current.length > (4u << 20))
            return;
        length = current.length;
        if (offset >= length) break;
        const uint32_t n = length - offset > sizeof(chunk) ? sizeof(chunk) : length - offset;
        if (!AcpiInventoryRead(0, offset, chunk, n, current) || current.length != length) return;
        BrookShaAdd(&hash, chunk, n);
        offset += n;
    }
    BrookShaFinish(&hash, id.dsdtSha256);
    id.dsdtHashed = true;
}

// ---- CPU ----------------------------------------------------------------

void Cpuid(uint32_t leaf, uint32_t sub, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(sub));
}

void Vendor12(uint32_t b, uint32_t c, uint32_t d, char (&out)[13]) {
    __builtin_memcpy(out, &b, 4);
    __builtin_memcpy(out + 4, &c, 4);
    __builtin_memcpy(out + 8, &d, 4);
    out[12] = 0;
}

void ReadCpu(platform::CpuIdentity& cpu) {
    uint32_t a, b, c, d;
    Cpuid(0, 0, a, b, c, d);
    const uint32_t maxLeaf = a;
    // Leaf 0 returns the vendor in EBX, EDX, ECX order.
    Vendor12(b, d, c, cpu.vendor);
    if (maxLeaf < 1) return;
    Cpuid(1, 0, a, b, c, d);
    platform::DecodeCpuSignature(a, cpu.family, cpu.model, cpu.stepping);
    cpu.mwait = (c >> 3) & 1;
    cpu.hypervisor = (c >> 31) & 1;
    if (maxLeaf >= 5 && cpu.mwait) {
        uint32_t a5, b5, c5, d5;
        Cpuid(5, 0, a5, b5, c5, d5);
        cpu.mwaitSubstates = d5;
    }
    if (maxLeaf >= 6) {
        uint32_t a6, b6, c6, d6;
        Cpuid(6, 0, a6, b6, c6, d6);
        cpu.arat = (a6 >> 2) & 1;
    }
    if (cpu.hypervisor) {
        Cpuid(0x40000000u, 0, a, b, c, d);
        Vendor12(b, c, d, cpu.hypervisorVendor);
        for (char& ch : cpu.hypervisorVendor) if (ch && (ch < 0x20 || ch > 0x7e)) ch = '?';
        return;
    }
    // IA32_BIOS_SIGN_ID after CPUID(1), as hw_inventory reads it; bare-metal
    // Intel only (VMs may not implement the MSR).
    const bool intel = platform::identity_detail::StrEq(cpu.vendor, "GenuineIntel");
    if (intel) {
        cpu.microcode = uint32_t(ReadMsr(0x8b) >> 32);
        cpu.microcodeKnown = true;
    }
}

// ---- PCI ----------------------------------------------------------------

void ReadPci(platform::PlatformIdentity& id) {
    const uint32_t count = PciBootInventoryCount();
    id.pciCount = 0;
    for (uint32_t i = 0; i < count; ++i) {
        PciBootEntry e{};
        if (!PciBootInventoryRead(i, &e)) continue;
        if (id.pciCount >= platform::PlatformPciMax) { id.pciTruncated = true; break; }
        auto& p = id.pci[id.pciCount++];
        p.bus = e.device.bus; p.dev = e.device.dev; p.fn = e.device.fn;
        p.vendor = e.device.vendorId; p.device = e.device.deviceId;
        p.revision = e.revision;
        p.subVendor = e.subsystemVendor; p.subDevice = e.subsystemDevice;
        p.classCode = e.device.classCode; p.subclass = e.device.subclass; p.progIf = e.device.progIf;
    }
}

} // namespace

namespace platform {
const PlatformIdentity& Identity() { return g_identity; }
} // namespace platform

void PlatformIdentityCaptureHandoff(const BootProtocol* boot) {
    g_handoffSmbiosValid = BootHasSmbios(boot);
    g_handoffSmbios = g_handoffSmbiosValid ? boot->smbios : BootSmbios{};
}

void PlatformIdentityCapture(const BootProtocol* boot) {
    if (g_identity.captured) return;
    auto& id = g_identity;
    ReadDmi(boot, id);
    ReadAcpi(id);
    ReadCpu(id.cpu);
    ReadPci(id);
    __atomic_store_n(&id.captured, true, __ATOMIC_RELEASE);
    // Before KLogInit() the file log drops lines: serial now, and
    // QuirksLogBoot() repeats the summary into BROOK.LOG.
    char line[256];
    platform::FormatIdentitySummary(id, line, sizeof(line));
    SerialPrintf("%s\n", line);
}

uint32_t PlatformIdentityFormat(char* out, uint32_t capacity) {
    return platform::FormatIdentity(g_identity, out, capacity);
}

} // namespace brook
