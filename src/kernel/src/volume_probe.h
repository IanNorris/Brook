#pragma once
// volume_probe.h -- pure helpers for the removable-volume automounter
// (volumes.cpp): filesystem identification from the first sectors, label and
// UUID extraction, /media name sanitizing and de-duplication, the per-volume
// read-write allowlist, and the parent-disk seal plan.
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
} // namespace volume_probe

// Classify a volume from its first 4 KiB (head must hold >= 2048 bytes so the
// ext superblock at 1024 is included). Reads nothing else.
inline VolumeIdentity VolumeProbe(const uint8_t* head, uint32_t bytes) {
    using namespace volume_probe;
    VolumeIdentity id{};
    if (!head || bytes < 2048) return id;
    if (Same(head, "BRKVOL1\0", 8)) { id.fs = VolumeFs::Brkvol; id.unsupported = "encrypted (BRKVOL1)"; return id; }
    if (Same(head, "LUKS\xba\xbe", 6)) { id.fs = VolumeFs::Luks; id.unsupported = "encrypted (LUKS)"; return id; }
    if (Same(head + 3, "-FVE-FS-", 8)) { id.fs = VolumeFs::BitLocker; id.unsupported = "encrypted (BitLocker)"; return id; }
    if (Same(head + 3, "NTFS    ", 8) && head[510] == 0x55 && head[511] == 0xaa) {
        id.fs = VolumeFs::Ntfs;
        const uint64_t serial = uint64_t(Le32(head + 0x48)) | (uint64_t(Le32(head + 0x4c)) << 32);
        for (unsigned i = 0; i < 16; ++i) id.uuid[i] = HexUpper(unsigned(serial >> (60 - 4 * i)));
        id.uuid[16] = 0;
        return id; // label lives in $Volume; the NTFS driver supplies it
    }
    if (Same(head + 3, "EXFAT   ", 8)) {
        id.fs = VolumeFs::ExFat;
        id.unsupported = "exFAT is not enabled in the FAT driver";
        const uint32_t serial = Le32(head + 100);
        for (unsigned i = 0; i < 4; ++i) id.uuid[i] = HexUpper(serial >> (28 - 4 * i));
        id.uuid[4] = '-';
        for (unsigned i = 0; i < 4; ++i) id.uuid[5 + i] = HexUpper(serial >> (12 - 4 * i));
        id.uuid[9] = 0;
        return id;
    }
    // Linux swap signature at the end of the first page.
    if (bytes >= 4096 && (Same(head + 4086, "SWAPSPACE2", 10) || Same(head + 4086, "SWAP-SPACE", 10))) {
        id.fs = VolumeFs::Swap; id.unsupported = "swap"; return id;
    }
    const uint8_t* sb = head + 1024;
    if (Le16(sb + 56) == 0xef53) {
        const uint32_t compat = Le32(sb + 92), incompat = Le32(sb + 96);
        constexpr uint32_t IncompatFiletype = 0x2, IncompatRecover = 0x4, IncompatJournalDev = 0x8;
        constexpr uint32_t CompatJournal = 0x4;
        const uint32_t revision = Le32(sb + 76);
        id.fs = (incompat & ~(IncompatFiletype | IncompatRecover)) ? VolumeFs::Ext4 :
                (compat & CompatJournal) ? VolumeFs::Ext3 : VolumeFs::Ext2;
        if (revision >= 1) {
            CopyLabel(id.label, sizeof(id.label), sb + 120, 16);
            const uint8_t* u = sb + 104;
            unsigned at = 0;
            for (unsigned i = 0; i < 16; ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10) id.uuid[at++] = '-';
                id.uuid[at++] = Hex(u[i] >> 4);
                id.uuid[at++] = Hex(u[i]);
            }
            id.uuid[at] = 0;
        }
        if (incompat & IncompatJournalDev) id.unsupported = "external journal device";
        else if (incompat & IncompatRecover) id.unsupported = "journal needs recovery (replay it on Linux first)";
        else if (id.fs == VolumeFs::Ext4) id.unsupported = "ext4 features (extents/64bit/flex_bg) not supported read-only yet";
        return id;
    }
    // FAT: a plausible BPB (power-of-two sector size and cluster size,
    // reserved sectors, FAT count, media byte). Not an MBR partition table.
    const uint16_t sector = Le16(head + 11);
    const uint8_t perCluster = head[13];
    const uint16_t reserved = Le16(head + 14);
    const uint8_t fats = head[16];
    const uint16_t rootEntries = Le16(head + 17);
    const uint32_t total = Le16(head + 19) ? Le16(head + 19) : Le32(head + 32);
    const uint32_t fatSectors = Le16(head + 22) ? Le16(head + 22) : Le32(head + 36);
    const bool jump = head[0] == 0xeb || head[0] == 0xe9;
    const bool sectorOk = sector >= 512 && sector <= 4096 && !(sector & (sector - 1));
    const bool clusterOk = perCluster && !(perCluster & (perCluster - 1));
    if (!jump || !sectorOk || !clusterOk || !reserved || !fats || fats > 2 || !total || !fatSectors ||
        (head[21] != 0xf0 && head[21] < 0xf8) || head[510] != 0x55 || head[511] != 0xaa)
        return id;
    const uint32_t rootSectors = (uint32_t(rootEntries) * 32 + sector - 1) / sector;
    const uint64_t meta = uint64_t(reserved) + uint64_t(fats) * fatSectors + rootSectors;
    if (meta >= total) return id;
    const uint64_t clusters = (total - meta) / perCluster;
    const bool fat32 = !rootEntries && !Le16(head + 22);
    id.fs = fat32 ? VolumeFs::Fat32 : clusters < 4085 ? VolumeFs::Fat12 : VolumeFs::Fat16;
    const uint8_t* ext = head + (fat32 ? 64 : 36); // extended BPB: drive, reserved, signature
    if (ext[2] == 0x29 || ext[2] == 0x28) {
        const uint32_t serial = Le32(ext + 3);
        for (unsigned i = 0; i < 4; ++i) id.uuid[i] = HexUpper(serial >> (28 - 4 * i));
        id.uuid[4] = '-';
        for (unsigned i = 0; i < 4; ++i) id.uuid[5 + i] = HexUpper(serial >> (12 - 4 * i));
        id.uuid[9] = 0;
        if (ext[2] == 0x29) {
            CopyLabel(id.label, sizeof(id.label), ext + 7, 11);
            if (Same(reinterpret_cast<const uint8_t*>(id.label), "NO NAME", 8)) id.label[0] = 0;
        }
    }
    const uint64_t units = sector / 512;
    if (fat32) {
        const uint32_t rootCluster = Le32(head + 44);
        if (rootCluster >= 2 && rootCluster - 2 < clusters) {
            id.fatRootSector = (meta + uint64_t(rootCluster - 2) * perCluster) * units;
            id.fatRootBytes = uint32_t(perCluster) * sector;
        }
    } else if (rootSectors) {
        id.fatRootSector = (uint64_t(reserved) + uint64_t(fats) * fatSectors) * units;
        id.fatRootBytes = rootSectors * sector;
    }
    if (id.fatRootBytes > 4096) id.fatRootBytes = 4096; // the label entry is near the start
    return id;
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
