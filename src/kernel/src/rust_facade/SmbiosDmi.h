#pragma once
// Pure SMBIOS/DMI conversions. The original stays in use until cutover.
#include "platform/smbios_dmi.h"
#include "brook_rust.h"
#include <string.h>

namespace brook::rust_facade {

inline bool SmbiosParseEntry(const uint8_t* entry, size_t bytes, SmbiosEntry& out) {
    // The caller owns the initialized copy and is blocked while it is lent.
    const auto result = brook_rust_firmware_system_management_bios_parse_entry({entry, entry ? bytes : 0});
    out = {};
    out.tableAddress = result.table_address;
    out.tableBytes = result.table_bytes;
    out.structureCount = result.structure_count;
    out.major = result.major;
    out.minor = result.minor;
    out.is64 = result.is64;
    return result.valid;
}

inline bool SmbiosParseTable(const uint8_t* table, size_t bytes, uint16_t structureCount, DmiInfo& out) {
    const bool readable = table && bytes <= SmbiosTableMaxBytes;
    const auto result = brook_rust_firmware_system_management_bios_parse_table(
        {readable ? table : nullptr, readable ? bytes : 0}, structureCount);
    out = {};
    out.valid = result.valid;
    out.smbiosMajor = result.smbios_major;
    out.smbiosMinor = result.smbios_minor;
    static_assert(sizeof(result.bios_vendor) == DmiFieldBytes);
    memcpy(out.biosVendor, result.bios_vendor, DmiFieldBytes);
    memcpy(out.biosVersion, result.bios_version, DmiFieldBytes);
    memcpy(out.biosDate, result.bios_date, DmiFieldBytes);
    memcpy(out.sysVendor, result.system_vendor, DmiFieldBytes);
    memcpy(out.productName, result.product_name, DmiFieldBytes);
    memcpy(out.productVersion, result.product_version, DmiFieldBytes);
    memcpy(out.boardVendor, result.board_vendor, DmiFieldBytes);
    memcpy(out.boardName, result.board_name, DmiFieldBytes);
    return out.valid;
}

namespace smbios_detail {
inline BrookRustForeignBytes StringBytes(const char* value) {
    // Original C-string contract: a non-null value has a readable NUL terminator.
    return {reinterpret_cast<const uint8_t*>(value), value ? strlen(value) : 0};
}
} // namespace smbios_detail

inline bool DmiFieldIs(const char* value, const char* expected) {
    // A wildcard pattern returns immediately without reading the value.
    return brook_rust_firmware_system_management_bios_field_is(
        smbios_detail::StringBytes(expected ? value : nullptr), smbios_detail::StringBytes(expected));
}

inline bool DmiDellBiosRevision(const char* version, uint32_t& revision) {
    const auto result = brook_rust_firmware_system_management_bios_dell_bios_revision(smbios_detail::StringBytes(version));
    revision = result.revision;
    return result.valid;
}
} // namespace brook::rust_facade
