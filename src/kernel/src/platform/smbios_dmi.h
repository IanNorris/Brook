#pragma once
// platform/smbios_dmi.h -- pure SMBIOS entry-point and structure-table parsing
// for the DMI identity fields (ported from work/dell-ostp-quirk, 28 Nov;
// host-tested in src/tests/test_smbios_dmi). No memory access happens here:
// callers copy the entry point and the table out of firmware memory first.
//
// Supported: the 2.1+ 32-bit entry point ("_SM_" + "_DMI_") and the 3.0
// 64-bit entry point ("_SM3_"). Only type 0 (BIOS) and type 1 (system) are
// decoded, plus type 2 (baseboard) for diagnostics.
#include <stddef.h>
#include <stdint.h>

namespace brook {

constexpr uint32_t SmbiosTableMaxBytes = 64 * 1024; // the 2.x WORD length bound; 3.x tables are far smaller in practice
constexpr uint32_t DmiFieldBytes = 64;

struct SmbiosEntry {
    uint64_t tableAddress = 0;
    uint32_t tableBytes = 0;     // 2.x: exact length; 3.x: maximum size
    uint16_t structureCount = 0; // 2.x only; 0 = walk to the end-of-table (type 127)
    uint8_t major = 0, minor = 0;
    bool is64 = false;
};

struct DmiInfo {
    bool valid = false;
    uint8_t smbiosMajor = 0, smbiosMinor = 0;
    char biosVendor[DmiFieldBytes]{};
    char biosVersion[DmiFieldBytes]{};
    char biosDate[DmiFieldBytes]{};
    char sysVendor[DmiFieldBytes]{};
    char productName[DmiFieldBytes]{};
    char productVersion[DmiFieldBytes]{};
    char boardVendor[DmiFieldBytes]{};
    char boardName[DmiFieldBytes]{};
};

namespace smbios_detail {
inline bool Same(const uint8_t* p, const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i) if (p[i] != uint8_t(s[i])) return false;
    return true;
}
inline bool SumZero(const uint8_t* p, size_t n) {
    uint8_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum = uint8_t(sum + p[i]);
    return sum == 0;
}
inline uint16_t Get16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t Get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t Get64(const uint8_t* p) { return uint64_t(Get32(p)) | uint64_t(Get32(p + 4)) << 32; }

// Copy string number `index` (1-based) of the structure whose string set
// starts at `strings` and ends before `end`. Index 0 means "no string".
// Non-printable bytes become '?'; trailing blanks are trimmed (Dell pads).
inline void CopyString(const uint8_t* strings, const uint8_t* end, uint8_t index, char (&out)[DmiFieldBytes]) {
    out[0] = 0;
    if (!index) return;
    const uint8_t* p = strings;
    for (uint8_t i = 1; i < index; ++i) {
        while (p < end && *p) ++p;
        if (p >= end) return;
        ++p;
        if (p >= end || !*p) return; // reached the double NUL: fewer strings than index
    }
    size_t n = 0;
    while (p < end && *p && n + 1 < DmiFieldBytes) {
        const uint8_t c = *p++;
        out[n++] = (c >= 0x20 && c < 0x7f) ? char(c) : '?';
    }
    while (n && out[n - 1] == ' ') --n;
    out[n] = 0;
}
} // namespace smbios_detail

// Validate an entry point copied from firmware (at least 0x20 bytes for 2.x,
// 0x18 for 3.x). Checks anchors, lengths and both checksums.
inline bool SmbiosParseEntry(const uint8_t* ep, size_t bytes, SmbiosEntry& out) {
    using namespace smbios_detail;
    out = {};
    if (!ep) return false;
    if (bytes >= 0x18 && Same(ep, "_SM3_", 5)) {
        const uint8_t length = ep[6];
        if (length < 0x18 || length > bytes || !SumZero(ep, length)) return false;
        out.major = ep[7]; out.minor = ep[8];
        out.tableBytes = Get32(ep + 0x0c);
        out.tableAddress = Get64(ep + 0x10);
        out.is64 = true;
        return out.tableAddress && out.tableBytes >= 4;
    }
    if (bytes >= 0x1f && Same(ep, "_SM_", 4)) {
        const uint8_t length = ep[5];
        // 0x1f is the specified length; 2.1 firmware commonly reports 0x1e.
        if ((length != 0x1f && length != 0x1e) || length > bytes || !SumZero(ep, length)) return false;
        if (!Same(ep + 0x10, "_DMI_", 5) || !SumZero(ep + 0x10, 0x0f)) return false;
        out.major = ep[6]; out.minor = ep[7];
        out.tableBytes = Get16(ep + 0x16);
        out.tableAddress = Get32(ep + 0x18);
        out.structureCount = Get16(ep + 0x1c);
        return out.tableAddress && out.tableBytes >= 4;
    }
    return false;
}

// Walk the structure table. Returns true when type 1 was found (the fields
// quirks match on); the walk stops at type 127, the declared count, a
// truncated structure or the end of the buffer.
inline bool SmbiosParseTable(const uint8_t* table, size_t bytes, uint16_t structureCount, DmiInfo& out) {
    using namespace smbios_detail;
    out = {};
    if (!table || bytes < 4 || bytes > SmbiosTableMaxBytes) return false;
    const uint8_t* p = table;
    const uint8_t* end = table + bytes;
    bool system = false;
    for (uint32_t seen = 0; p + 4 <= end && (!structureCount || seen < structureCount); ++seen) {
        const uint8_t type = p[0], length = p[1];
        if (length < 4 || p + length > end) break;
        const uint8_t* strings = p + length;
        const uint8_t* next = strings;
        // The string set ends with a double NUL (an empty set is just two NULs).
        while (next + 1 < end && (next[0] || next[1])) ++next;
        if (next + 1 >= end) break;
        next += 2;
        if (type == 0 && length >= 0x09) {
            CopyString(strings, next, p[4], out.biosVendor);
            CopyString(strings, next, p[5], out.biosVersion);
            CopyString(strings, next, p[8], out.biosDate);
        } else if (type == 1 && length >= 0x08 && !system) {
            CopyString(strings, next, p[4], out.sysVendor);
            CopyString(strings, next, p[5], out.productName);
            CopyString(strings, next, p[6], out.productVersion);
            system = true;
        } else if (type == 2 && length >= 0x06 && !out.boardVendor[0]) {
            CopyString(strings, next, p[4], out.boardVendor);
            CopyString(strings, next, p[5], out.boardName);
        } else if (type == 127) {
            break;
        }
        p = next;
    }
    out.valid = system;
    return system;
}

// Exact string match after trimming (both sides already trimmed by the
// parser for DMI fields); nullptr in a match pattern means "any".
inline bool DmiFieldIs(const char* value, const char* expected) {
    if (!expected) return true;
    if (!value) return false;
    while (*value && *value == *expected) { ++value; ++expected; }
    return !*value && !*expected;
}

// Dell BIOS versions are "A<nn>" (A00..A99); older/other vendors use dotted
// numbers. Returns false when the version does not have the A<nn> form, so a
// range match on an unexpected format fails closed.
inline bool DmiDellBiosRevision(const char* version, uint32_t& revision) {
    revision = 0;
    if (!version || version[0] != 'A' || !version[1]) return false;
    for (const char* p = version + 1; *p; ++p) {
        if (*p < '0' || *p > '9' || revision > 9999) return false;
        revision = revision * 10 + uint32_t(*p - '0');
    }
    return true;
}

} // namespace brook
