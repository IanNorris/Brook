# SMBIOS structure tables

Status: Filled in by #145 (SMBIOS entry and DMI table parsing).

## What it is

System Management BIOS (SMBIOS) supplies firmware-described machine identity. An entry point identifies the physical address and byte count of a structure table.

## Why an OS cares

Hardware quirks can depend on BIOS revisions or system product identity. Brook uses the DMI fields for these matches, with one kernel build across machines.

## Data layout or protocol

| Entry point | Address | Size | Integrity |
|---|---|---|---|
| SMBIOS 2.x (`_SM_`) | 32-bit | Exact 16-bit byte count | Full and `_DMI_` intermediate checksums |
| SMBIOS 3.x (`_SM3_`) | 64-bit | Maximum 32-bit byte count | Full checksum |

Each structure has a four-byte header containing type, formatted length and handle. The formatted area is followed by a set of NUL-terminated strings, ending in a double NUL. A formatted string index is one-based and zero means no string. Brook decodes types 0 (BIOS), 1 (system), and 2 (baseboard). Type 127 marks the table's end. The copied table's byte length and declared count bound the walk. The identity parser normalizes non-printable bytes and trims trailing spaces before matching fields.

## Pitfalls

A firmware entry's reported length and address are data that the caller must validate before copying. The parser consumes an initialized copy in caller-owned memory. Structures or string sets incomplete within that copy end the walk. The result is valid when a system structure has been decoded.

## References

- [Original Brook parser](../../src/kernel/src/platform/smbios_dmi.h) and [Rust port](../../rust/kernel/src/firmware/system_management_bios/SmbiosDmi.rs).
- DMTF, SMBIOS Reference Specification (DSP0134).
