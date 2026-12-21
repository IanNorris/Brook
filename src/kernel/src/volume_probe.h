#pragma once
// volume_probe.h -- pure helpers for the removable-volume automounter
// (volumes.cpp): filesystem identification from the first sectors, label and
// UUID extraction, /media name sanitizing and de-duplication, the per-volume
// read-write policy (defaults, allowlist, opt-out, Windows and multi-boot
// disks), and the parent-disk seal plan.
//
// Nothing here performs I/O. The caller reads the sectors (reads only) and
// passes them in, so every rule is covered by host tests
// (src/tests/test_volume_probe).
#include <stdint.h>

namespace brook {

enum class VolumeFs : uint8_t {
    Unknown, Fat12, Fat16, Fat32, ExFat, Ntfs, BitLocker, Ext2, Ext3, Ext4,
    Luks, Brkvol, Swap,
};

inline const char* VolumeFsName(VolumeFs fs) {
    switch (fs) {
    case VolumeFs::Fat12: return "fat12";
    case VolumeFs::Fat16: return "fat16";
    case VolumeFs::Fat32: return "fat32";
    case VolumeFs::ExFat: return "exfat";
    case VolumeFs::Ntfs: return "ntfs";
    case VolumeFs::BitLocker: return "bitlocker";
    case VolumeFs::Ext2: return "ext2";
    case VolumeFs::Ext3: return "ext3";
    case VolumeFs::Ext4: return "ext4";
    case VolumeFs::Luks: return "luks";
    case VolumeFs::Brkvol: return "brkvol";
    case VolumeFs::Swap: return "swap";
    case VolumeFs::Unknown: break;
    }
    return "unknown";
}

inline bool VolumeFsIsFat(VolumeFs fs) {
    return fs == VolumeFs::Fat12 || fs == VolumeFs::Fat16 || fs == VolumeFs::Fat32;
}

struct VolumeIdentity {
    VolumeFs fs = VolumeFs::Unknown;
    char label[48]{};   // printable, trailing padding removed; may be empty
    char uuid[40]{};    // FAT "ABCD-1234", ext lowercase hex with dashes, NTFS 16 hex
    // Why a recognized filesystem cannot be mounted by the automounter, or null.
    const char* unsupported = nullptr;
    // FAT: first sector of the root directory (FAT12/16) or of the root
    // cluster (FAT32), in 512-byte units from the volume start, for the
    // optional root-directory label lookup (VolumeFatRootLabel).
    uint64_t fatRootSector = 0;
    uint32_t fatRootBytes = 0;
    // Set by the caller after reading the root directory (VolumeFatRootIsBrookBoot).
    bool brookBoot = false;
    // Set by the caller: a multi-boot stick marker in the FAT root
    // (VolumeFatRootIsMultiboot) or label (VolumeLabelIsMultiboot).
    bool multiboot = false;
    // Why the driver must not write this volume even when allowlisted
    // (ext: not cleanly unmounted or features the ext2 writer does not
    // maintain), or null.
    const char* writeBlocked = nullptr;
};

namespace volume_probe {
inline uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
inline bool Same(const uint8_t* p, const char* text, unsigned n) {
    for (unsigned i = 0; i < n; ++i) if (p[i] != uint8_t(text[i])) return false;
    return true;
}
// Copy a fixed-width on-disk label: stop at NUL, map control/non-ASCII bytes
// to '_', strip trailing spaces.
inline void CopyLabel(char* out, unsigned capacity, const uint8_t* in, unsigned n) {
    unsigned used = 0;
    for (unsigned i = 0; i < n && used + 1 < capacity; ++i) {
        const uint8_t c = in[i];
        if (!c) break;
        out[used++] = (c < 0x20 || c > 0x7e) ? '_' : char(c);
    }
    while (used && out[used - 1] == ' ') --used;
    out[used] = 0;
}
inline char Hex(unsigned v) { return "0123456789abcdef"[v & 15]; }
inline char HexUpper(unsigned v) { return "0123456789ABCDEF"[v & 15]; }


// The dispatcher requires the complete ext superblock prefix. The swap marker
// is farther out and has its own length check.
constexpr uint32_t ProbeMinimumBytes = 2048;
constexpr uint32_t ProbePageBytes = 4096;
constexpr uint32_t BootOemOffset = 3;
constexpr uint32_t BootOemBytes = 8;
constexpr uint32_t BrkvolMagicBytes = 8;
constexpr uint32_t LuksMagicBytes = 6;
constexpr uint32_t BootSignatureOffset = 510;
constexpr uint16_t BootSignature = 0xaa55;
constexpr uint32_t NtfsSerialLowOffset = 0x48;
constexpr uint32_t NtfsSerialHighOffset = 0x4c;
constexpr uint32_t ExFatSerialOffset = 100;
constexpr uint32_t SwapSignatureBytes = 10;
constexpr uint32_t SwapSignatureOffset = ProbePageBytes - SwapSignatureBytes;

constexpr uint32_t ExtSuperblockOffset = 1024;
constexpr uint32_t ExtMagicOffset = 56;
constexpr uint16_t ExtMagic = 0xef53;
constexpr uint32_t ExtStateOffset = 58;
constexpr uint32_t ExtRevisionOffset = 76;
constexpr uint32_t ExtCompatOffset = 92;
constexpr uint32_t ExtIncompatOffset = 96;
constexpr uint32_t ExtRoCompatOffset = 100;
constexpr uint32_t ExtUuidOffset = 104;
constexpr uint32_t ExtLabelOffset = 120;
constexpr uint32_t ExtUuidBytes = 16;
constexpr uint32_t ExtLabelBytes = 16;
constexpr uint16_t ExtClean = 1;
constexpr uint16_t ExtErrors = 2;

constexpr uint32_t FatSectorSizeOffset = 11;
constexpr uint32_t FatSectorsPerClusterOffset = 13;
constexpr uint32_t FatReservedSectorsOffset = 14;
constexpr uint32_t FatCountOffset = 16;
constexpr uint32_t FatRootEntriesOffset = 17;
constexpr uint32_t FatTotalSectors16Offset = 19;
constexpr uint32_t FatMediaOffset = 21;
constexpr uint32_t FatSectors16Offset = 22;
constexpr uint32_t FatTotalSectors32Offset = 32;
constexpr uint32_t FatSectors32Offset = 36;
constexpr uint32_t FatRootClusterOffset = 44;
constexpr uint32_t FatExtendedBpbOffset = 36;
constexpr uint32_t Fat32ExtendedBpbOffset = 64;
constexpr uint32_t FatSerialSignatureOffset = 2;
constexpr uint32_t FatSerialOffset = 3;
constexpr uint32_t FatLabelOffset = 7;
constexpr uint32_t FatLabelBytes = 11;
constexpr uint32_t FatDirectoryEntryBytes = 32;
constexpr uint32_t Fat12ClusterThreshold = 4085;
constexpr uint32_t FatSectorMinimum = 512;
constexpr uint32_t FatSectorMaximum = 4096;
constexpr uint32_t FatRootReadMaximum = 4096;
constexpr uint32_t FatRootSectorUnitBytes = 512;

// These per-family probes are internal to VolumeProbe. They receive a head
// already checked to be at least ProbeMinimumBytes, and return Unknown on
// a nonmatching signature.
inline VolumeIdentity VolumeProbeEncrypted(const uint8_t* head) {
    VolumeIdentity id{};
    if (Same(head, "BRKVOL1\0", BrkvolMagicBytes)) {
        id.fs = VolumeFs::Brkvol;
        id.unsupported = "encrypted (BRKVOL1)";
    } else if (Same(head, "LUKS\xba\xbe", LuksMagicBytes)) {
        id.fs = VolumeFs::Luks;
        id.unsupported = "encrypted (LUKS)";
    } else if (Same(head + BootOemOffset, "-FVE-FS-", BootOemBytes)) {
        id.fs = VolumeFs::BitLocker;
        id.unsupported = "encrypted (BitLocker)";
    }
    return id;
}

inline VolumeIdentity VolumeProbeNtfs(const uint8_t* head) {
    VolumeIdentity id{};
    if (!Same(head + BootOemOffset, "NTFS    ", BootOemBytes) ||
        Le16(head + BootSignatureOffset) != BootSignature) return id;
    id.fs = VolumeFs::Ntfs;
    const uint64_t serial = uint64_t(Le32(head + NtfsSerialLowOffset)) |
                            (uint64_t(Le32(head + NtfsSerialHighOffset)) << 32);
    for (unsigned i = 0; i < 16; ++i) id.uuid[i] = HexUpper(unsigned(serial >> (60 - 4 * i)));
    id.uuid[16] = 0;
    return id; // label lives in $Volume; the NTFS driver supplies it
}

// FAT and exFAT share the same 32-bit serial text format.
inline void VolumeProbeFormatFatSerial(char (&uuid)[40], uint32_t serial) {
    for (unsigned i = 0; i < 4; ++i) uuid[i] = HexUpper(serial >> (28 - 4 * i));
    uuid[4] = '-';
    for (unsigned i = 0; i < 4; ++i) uuid[5 + i] = HexUpper(serial >> (12 - 4 * i));
    uuid[9] = 0;
}

inline VolumeIdentity VolumeProbeExFat(const uint8_t* head) {
    VolumeIdentity id{};
    if (!Same(head + BootOemOffset, "EXFAT   ", BootOemBytes)) return id;
    id.fs = VolumeFs::ExFat;
    id.unsupported = "exFAT is not enabled in the FAT driver";
    VolumeProbeFormatFatSerial(id.uuid, Le32(head + ExFatSerialOffset));
    return id;
}

inline VolumeIdentity VolumeProbeSwap(const uint8_t* head, uint32_t bytes) {
    VolumeIdentity id{};
    // Linux swap signature at the end of the first page.
    if (bytes >= ProbePageBytes &&
        (Same(head + SwapSignatureOffset, "SWAPSPACE2", SwapSignatureBytes) ||
         Same(head + SwapSignatureOffset, "SWAP-SPACE", SwapSignatureBytes))) {
        id.fs = VolumeFs::Swap;
        id.unsupported = "swap";
    }
    return id;
}

inline VolumeIdentity VolumeProbeExt(const uint8_t* head) {
    VolumeIdentity id{};
    const uint8_t* sb = head + ExtSuperblockOffset;
    if (Le16(sb + ExtMagicOffset) != ExtMagic) return id;
    const uint32_t compat = Le32(sb + ExtCompatOffset), incompat = Le32(sb + ExtIncompatOffset);
    constexpr uint32_t IncompatFiletype = 0x2, IncompatRecover = 0x4, IncompatJournalDev = 0x8;
    constexpr uint32_t CompatJournal = 0x4;
    const uint32_t revision = Le32(sb + ExtRevisionOffset);
    id.fs = (incompat & ~(IncompatFiletype | IncompatRecover)) ? VolumeFs::Ext4 :
            (compat & CompatJournal) ? VolumeFs::Ext3 : VolumeFs::Ext2;
    if (revision >= 1) {
        CopyLabel(id.label, sizeof(id.label), sb + ExtLabelOffset, ExtLabelBytes);
        const uint8_t* uuid = sb + ExtUuidOffset;
        unsigned at = 0;
        for (unsigned i = 0; i < ExtUuidBytes; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10) id.uuid[at++] = '-';
            id.uuid[at++] = Hex(uuid[i] >> 4);
            id.uuid[at++] = Hex(uuid[i]);
        }
        id.uuid[at] = 0;
    }
    // Writes need a clean ext2/ext3 with only the classic read-only
    // compatible features (sparse_super, large_file).
    constexpr uint32_t RoCompatKnown = 0x1 | 0x2;
    const uint32_t roCompat = Le32(sb + ExtRoCompatOffset);
    const uint16_t state = Le16(sb + ExtStateOffset);
    if (!(state & ExtClean) || (state & ExtErrors)) id.writeBlocked = "not cleanly unmounted (check it on Linux)";
    else if (revision >= 1 && (roCompat & ~RoCompatKnown)) id.writeBlocked = "ext read-only-compatible features the writer does not maintain";
    if (incompat & IncompatJournalDev) id.unsupported = "external journal device";
    else if (incompat & IncompatRecover) id.unsupported = "journal needs recovery (replay it on Linux first)";
    else if (id.fs == VolumeFs::Ext4) id.unsupported = "ext4 features (extents/64bit/flex_bg) not supported read-only yet";
    return id;
}

inline VolumeIdentity VolumeProbeFat(const uint8_t* head) {
    VolumeIdentity id{};
    // FAT: a plausible BPB (power-of-two sector size and cluster size,
    // reserved sectors, FAT count, media byte). Not an MBR partition table.
    const uint16_t sector = Le16(head + FatSectorSizeOffset);
    const uint8_t perCluster = head[FatSectorsPerClusterOffset];
    const uint16_t reserved = Le16(head + FatReservedSectorsOffset);
    const uint8_t fats = head[FatCountOffset];
    const uint16_t rootEntries = Le16(head + FatRootEntriesOffset);
    const uint16_t total16 = Le16(head + FatTotalSectors16Offset);
    const uint32_t total = total16 ? total16 : Le32(head + FatTotalSectors32Offset);
    const uint16_t fatSectors16 = Le16(head + FatSectors16Offset);
    const uint32_t fatSectors = fatSectors16 ? fatSectors16 : Le32(head + FatSectors32Offset);
    const bool jump = head[0] == 0xeb || head[0] == 0xe9;
    const bool sectorOk = sector >= FatSectorMinimum && sector <= FatSectorMaximum && !(sector & (sector - 1));
    const bool clusterOk = perCluster && !(perCluster & (perCluster - 1));
    if (!jump || !sectorOk || !clusterOk || !reserved || !fats || fats > 2 || !total || !fatSectors ||
        (head[FatMediaOffset] != 0xf0 && head[FatMediaOffset] < 0xf8) || Le16(head + BootSignatureOffset) != BootSignature)
        return id;
    const uint32_t rootSectors = (uint32_t(rootEntries) * FatDirectoryEntryBytes + sector - 1) / sector;
    const uint64_t meta = uint64_t(reserved) + uint64_t(fats) * fatSectors + rootSectors;
    if (meta >= total) return id;
    const uint64_t clusters = (total - meta) / perCluster;
    const bool fat32 = !rootEntries && !fatSectors16;
    id.fs = fat32 ? VolumeFs::Fat32 : clusters < Fat12ClusterThreshold ? VolumeFs::Fat12 : VolumeFs::Fat16;
    const uint8_t* ext = head + (fat32 ? Fat32ExtendedBpbOffset : FatExtendedBpbOffset);
    if (ext[FatSerialSignatureOffset] == 0x29 || ext[FatSerialSignatureOffset] == 0x28) {
        VolumeProbeFormatFatSerial(id.uuid, Le32(ext + FatSerialOffset));
        if (ext[FatSerialSignatureOffset] == 0x29) {
            CopyLabel(id.label, sizeof(id.label), ext + FatLabelOffset, FatLabelBytes);
            if (Same(reinterpret_cast<const uint8_t*>(id.label), "NO NAME", 8)) id.label[0] = 0;
        }
    }
    const uint64_t units = sector / FatRootSectorUnitBytes;
    if (fat32) {
        const uint32_t rootCluster = Le32(head + FatRootClusterOffset);
        if (rootCluster >= 2 && rootCluster - 2 < clusters) {
            id.fatRootSector = (meta + uint64_t(rootCluster - 2) * perCluster) * units;
            id.fatRootBytes = uint32_t(perCluster) * sector;
        }
    } else if (rootSectors) {
        id.fatRootSector = (uint64_t(reserved) + uint64_t(fats) * fatSectors) * units;
        id.fatRootBytes = rootSectors * sector;
    }
    if (id.fatRootBytes > FatRootReadMaximum) id.fatRootBytes = FatRootReadMaximum; // the label entry is near the start
    return id;
}
} // namespace volume_probe

// Classify a volume from its first 4 KiB (head must hold >= 2048 bytes so the
// ext superblock at 1024 is included). Reads nothing else.
inline VolumeIdentity VolumeProbe(const uint8_t* head, uint32_t bytes) {
    using namespace volume_probe;
    if (!head || bytes < ProbeMinimumBytes) return {};
    VolumeIdentity id = VolumeProbeEncrypted(head);
    if (id.fs != VolumeFs::Unknown) return id;
    id = VolumeProbeNtfs(head);
    if (id.fs != VolumeFs::Unknown) return id;
    id = VolumeProbeExFat(head);
    if (id.fs != VolumeFs::Unknown) return id;
    id = VolumeProbeSwap(head, bytes);
    if (id.fs != VolumeFs::Unknown) return id;
    id = VolumeProbeExt(head);
    if (id.fs != VolumeFs::Unknown) return id;
    return VolumeProbeFat(head);
}

// The volume-label entry of a FAT root directory (attribute 0x08, not an LFN
// entry) overrides the BPB copy, as on Windows. Returns true when found.
// A root-directory entry by its 11-byte 8.3 name ("BROOK   CFG"), file or
// directory; long names are ignored (the short alias is always present).
inline bool VolumeFatRootHas(const uint8_t* dir, uint32_t bytes, const char* name83) {
    for (uint32_t at = 0; at + 32 <= bytes; at += 32) {
        const uint8_t* e = dir + at;
        if (e[0] == 0) return false;
        if (e[0] == 0xe5 || (e[11] & 0x3f) == 0x0f || (e[11] & 0x08)) continue;
        if (volume_probe::Same(e, name83, 11)) return true;
    }
    return false;
}

// Brook's own boot media: every boot set keeps BROOK.CFG and KERNEL\ in the
// ESP root. The automounter leaves such disks to the boot/update code.
inline bool VolumeFatRootIsBrookBoot(const uint8_t* dir, uint32_t bytes) {
    return VolumeFatRootHas(dir, bytes, "BROOK   CFG") || VolumeFatRootHas(dir, bytes, "KERNEL     ");
}

// Multi-boot sticks (Easy2Boot, Ventoy, YUMI, grub4dos) carry ISO payloads
// their owners do not want touched. Root markers: E2B's \_ISO, Ventoy's
// \ventoy, YUMI's \multiboot and grub4dos' grldr.
inline bool VolumeFatRootIsMultiboot(const uint8_t* dir, uint32_t bytes) {
    return VolumeFatRootHas(dir, bytes, "_ISO       ") || VolumeFatRootHas(dir, bytes, "VENTOY     ") ||
           VolumeFatRootHas(dir, bytes, "MULTIBOOT  ") || VolumeFatRootHas(dir, bytes, "GRLDR      ");
}

// Labels of multi-boot sticks: Ventoy's data ("Ventoy") and EFI ("VTOYEFI")
// partitions, E2B and YUMI defaults. Case-insensitive, exact.
inline bool VolumeLabelIsMultiboot(const char* label) {
    static const char* const names[] = {"VENTOY", "VTOYEFI", "E2B", "MULTIBOOT"};
    if (!label || !label[0]) return false;
    for (const char* name : names) {
        unsigned i = 0;
        while (label[i] && name[i] && (label[i] == name[i] || label[i] - 'a' + 'A' == name[i])) ++i;
        if (!label[i] && !name[i]) return true;
    }
    return false;
}

// Microsoft GPT partition types (Windows disks): basic data (also used by
// BitLocker volumes), reserved, recovery, LDM metadata/data, Storage Spaces.
// header is LBA 1; entries holds `bytes` of the entry array from its start.
inline bool VolumeGptHasMicrosoftType(const uint8_t* header, const uint8_t* entries, uint32_t bytes) {
    using namespace volume_probe;
    if (!header || !entries || !Same(header, "EFI PART", 8)) return false;
    const uint32_t count = Le32(header + 80), size = Le32(header + 84);
    if (size < 128 || size > 4096 || (size & 7)) return false;
    static const uint8_t types[][16] = {
        {0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7}, // basic data
        {0x16,0xe3,0xc9,0xe3,0x5c,0x0b,0xb8,0x4d,0x81,0x7d,0xf9,0x2d,0xf0,0x02,0x15,0xae}, // reserved
        {0xa4,0xbb,0x94,0xde,0xd1,0x06,0x40,0x4d,0xa1,0x6a,0xbf,0xd5,0x01,0x79,0xd6,0xac}, // recovery
        {0xaa,0xc8,0x08,0x58,0x8f,0x7e,0xe0,0x42,0x85,0xd2,0xe1,0xe9,0x04,0x34,0xcf,0xb3}, // LDM metadata
        {0xa0,0x60,0x9b,0xaf,0x31,0x14,0x62,0x4f,0xbc,0x68,0x33,0x11,0x71,0x4a,0x69,0xad}, // LDM data
        {0x8f,0xaf,0x5c,0xe7,0x80,0xf6,0xee,0x4c,0xaf,0xa3,0xb0,0x01,0xe5,0x6e,0xfc,0x2d}, // Storage Spaces
    };
    for (uint64_t at = 0, n = 0; n < count && at + size <= bytes; ++n, at += size)
        for (const auto& type : types) {
            bool match = true;
            for (unsigned i = 0; i < 16 && match; ++i) match = entries[at + i] == type[i];
            if (match) return true;
        }
    return false;
}

inline bool VolumeFatRootLabel(const uint8_t* dir, uint32_t bytes, char* out, unsigned capacity) {
    for (uint32_t at = 0; at + 32 <= bytes; at += 32) {
        const uint8_t* e = dir + at;
        if (e[0] == 0) return false;          // end of directory
        if (e[0] == 0xe5) continue;           // deleted
        if ((e[11] & 0x3f) == 0x0f) continue; // long-name entry
        if ((e[11] & 0x18) == 0x08) {
            volume_probe::CopyLabel(out, capacity, e, 11);
            if (out[0] == char(0x05)) out[0] = char(0xe5);
            return out[0] != 0;
        }
    }
    return false;
}

// /media component for a volume: the label when usable, else the fallback
// (the Brook device name, e.g. "usb1p1", which keeps legacy paths). Strips
// '/', '\\' and control bytes; a leading '.' (GIO hides "/." paths) becomes
// '_'. Spaces are kept: mountinfo and /proc/mounts escape them.
inline void VolumeMediaName(const char* label, const char* fallback, char* out, unsigned capacity) {
    if (!out || capacity < 2) return;
    unsigned used = 0;
    const char* source = label;
    for (int pass = 0; pass < 2 && !used; ++pass, source = fallback) {
        if (!source) continue;
        for (unsigned i = 0; source[i] && used + 1 < capacity && used < 40; ++i) {
            const unsigned char c = static_cast<unsigned char>(source[i]);
            char mapped = (c < 0x20 || c > 0x7e || c == '/' || c == '\\') ? '_' : char(c);
            if (!used && mapped == '.') mapped = '_';
            if (!used && mapped == ' ') continue;
            out[used++] = mapped;
        }
        while (used && out[used - 1] == ' ') --used;
    }
    if (!used) out[used++] = '_';
    out[used] = 0;
}

// Append "-2", "-3" ... until taken(name) is false. Returns false if no free
// name was found within the bound.
template <typename Taken>
inline bool VolumeUniqueName(char* name, unsigned capacity, Taken taken) {
    if (!taken(name)) return true;
    unsigned base = 0;
    while (name[base]) ++base;
    for (unsigned n = 2; n < 100; ++n) {
        char suffix[4];
        unsigned length = 0;
        suffix[length++] = '-';
        if (n >= 10) suffix[length++] = char('0' + n / 10);
        suffix[length++] = char('0' + n % 10);
        unsigned at = base;
        if (at + length + 1 > capacity) at = capacity - length - 1;
        for (unsigned i = 0; i < length; ++i) name[at + i] = suffix[i];
        name[at + length] = 0;
        if (!taken(name)) return true;
    }
    return false;
}

// Read-write allowlist (/etc/brook-volumes-rw): one filesystem UUID per
// line, as /proc/brook_volumes prints it ("ABCD-1234" for FAT, the dashed
// lowercase ext UUID). '#' starts a comment. Case-insensitive, exact match.
// An empty UUID never matches. Labels are deliberately not accepted.
inline bool VolumeAllowlisted(const char* list, uint32_t bytes, const char* uuid) {
    if (!list || !uuid || !uuid[0]) return false;
    auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; };
    uint32_t at = 0;
    while (at < bytes) {
        uint32_t end = at;
        while (end < bytes && list[end] != '\n') ++end;
        uint32_t a = at, b = end;
        for (uint32_t i = a; i < b; ++i) if (list[i] == '#') { b = i; break; }
        while (a < b && (list[a] == ' ' || list[a] == '\t' || list[a] == '\r')) ++a;
        while (b > a && (list[b - 1] == ' ' || list[b - 1] == '\t' || list[b - 1] == '\r')) --b;
        if (b > a) {
            uint32_t i = 0;
            while (a + i < b && uuid[i] && lower(list[a + i]) == lower(uuid[i])) ++i;
            if (a + i == b && !uuid[i]) return true;
        }
        at = end + 1;
    }
    return false;
}

// /etc/brook-volumes-ro: the same format; a line "*" opts out every volume.
inline bool VolumeOptedOut(const char* list, uint32_t bytes, const char* uuid) {
    return VolumeAllowlisted(list, bytes, "*") || VolumeAllowlisted(list, bytes, uuid);
}

// Read-write policy for one automounted volume, before the driver gate.
// Removable FAT and clean ext2 are read-write by default; NTFS, exFAT and
// ext4 are never written; ext3 only when allowlisted (its journal is neither
// replayed nor updated). A disk that carries anything of Windows (NTFS,
// BitLocker, a Microsoft GPT type) stays read-only even when allowlisted.
// Multi-boot sticks (E2B, Ventoy) are read-only unless allowlisted.
struct VolumeWriteInput {
    VolumeFs fs = VolumeFs::Unknown;
    const char* unsupported = nullptr;
    const char* writeBlocked = nullptr;
    bool allowlisted = false;   // /etc/brook-volumes-rw
    bool optedOut = false;      // /etc/brook-volumes-ro
    bool windowsDisk = false;
    bool multibootDisk = false;
};
struct VolumeWriteDecision { bool readWrite; const char* reason; };
inline VolumeWriteDecision VolumeDecideWrite(const VolumeWriteInput& in) {
    const bool writableFs = VolumeFsIsFat(in.fs) || in.fs == VolumeFs::Ext2 || in.fs == VolumeFs::Ext3;
    if (in.unsupported || !writableFs)
        return {false, in.fs == VolumeFs::Ntfs ? "NTFS is read-only" : "filesystem is read-only in Brook"};
    if (in.windowsDisk) return {false, "Windows disk (NTFS, BitLocker or Microsoft GPT type): read-only"};
    if (in.writeBlocked) return {false, in.writeBlocked};
    if (in.optedOut) return {false, "read-only (/etc/brook-volumes-ro)"};
    if (in.allowlisted) return {true, "read-write (allowlisted)"};
    if (in.multibootDisk) return {false, "multi-boot stick (E2B/Ventoy): read-only unless allowlisted"};
    if (in.fs == VolumeFs::Ext3) return {false, "ext3: read-only unless allowlisted (journal not maintained)"};
    return {true, "read-write (removable default)"};
}

// Parent-disk seal plan: everything outside the read-write extents. With no
// read-write extent the whole disk is one range. Extents must be sorted,
// non-overlapping and inside the disk; otherwise the plan is invalid and the
// caller seals the whole disk and mounts everything read-only.
struct VolumeExtent { uint64_t start, length; };
struct VolumeSealPlan {
    static constexpr unsigned MaxRanges = 16;
    VolumeExtent ranges[MaxRanges]{};
    unsigned count = 0;
    bool valid = false;
};
inline VolumeSealPlan VolumePlanDiskSeal(uint64_t diskBytes, const VolumeExtent* writable, unsigned count) {
    VolumeSealPlan plan{};
    if (!diskBytes) return plan;
    uint64_t cursor = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& e = writable[i];
        if (!e.length || e.start < cursor || e.start > diskBytes || e.length > diskBytes - e.start) return VolumeSealPlan{};
        if (e.start > cursor) {
            if (plan.count == VolumeSealPlan::MaxRanges) return VolumeSealPlan{};
            plan.ranges[plan.count++] = {cursor, e.start - cursor};
        }
        cursor = e.start + e.length;
    }
    if (cursor < diskBytes) {
        if (plan.count == VolumeSealPlan::MaxRanges) return VolumeSealPlan{};
        plan.ranges[plan.count++] = {cursor, diskBytes - cursor};
    }
    plan.valid = true;
    return plan;
}

} // namespace brook
