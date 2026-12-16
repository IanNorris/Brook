# GPT partition tables

Status: filled by port task #54 (strict_gpt_inventory.h, Rust twin).

## What it is
A GUID Partition Table (GPT) is how a modern disk records its partitions. The disk carries two copies of the table: a primary one near the start and a backup one at the end, so damage to either end can be detected and repaired. Each copy is a one-sector header plus an array of fixed-size entries, one per partition. A "protective" MBR in sector 0 makes old tools see one big partition of an unknown type instead of free space.

## Why an OS cares
An installer and the kernel both decide where to write based on this table. A table that is subtly wrong (overlapping partitions, an entry array that runs into the usable area, a stale backup) turns a routine install into data loss. Brook therefore validates strictly and refuses anything it does not fully understand, instead of guessing. A refusal is cheap; a wrong guess can destroy someone's files.

## Data layout or protocol
- Sector 0, protective MBR: signature 0x55 0xAA at bytes 510 and 511, up to four 16-byte entries from byte 446. A GPT disk has exactly one entry of type 0xEE starting at sector 1 and covering the disk (the length saturates at 32 bits for disks over 2 TiB). Other non-empty entries make it a "hybrid" MBR, which Brook reports rather than accepts silently.
- Sector 1 (primary) and the last sector (backup), GPT header: "EFI PART", revision 1.0, header size 92 to 512, a CRC-32 of the header computed with its own checksum field read as zero, the header's own LBA and its twin's LBA, the first and last usable sector, a disk GUID, the LBA of the entry array, the entry count and size, and a CRC-32 of the whole array. The bytes after the 92-byte header must be zero.
- Entry array: Brook accepts 1 to 128 entries of 128 to 8192 bytes (a power of two), at most 1 MiB. The primary array sits between the header and the first usable sector; the backup array sits just before the backup header, after the last usable sector. An entry is unused when its type GUID is all zero. A used entry needs a non-zero unique GUID, a range inside the usable area, first <= last, a zero tail beyond the 128 standard bytes, and no overlap or duplicate unique GUID with an earlier entry.
- The two copies must agree on count, entry size, array checksum, usable range, disk GUID and the array bytes.

Only 512-byte logical sectors are supported; a 4 KiB-sector disk is refused as "unsupported geometry".

## Pitfalls
- The header checksum must treat its own four bytes as zero while it is computed; checking the stored value against the stored bytes never matches.
- A header that passes its checksum but has a bad layout still has readable fields. The C++ filled its output header at that point, and the Rust twin reports the same, so callers can print what was found.
- The C++ read `entrySize` bytes of an entry without checking that it is at least 128. The twin refuses that case as "copies differ" (a deliberate, documented deviation in an unreachable state: an entry size below 128 cannot pass the header check).
- Lengths are implicit in the C++ interface (a pointer to "a sector", a pointer to "count times size bytes"). The Rust exports take explicit lengths and refuse any other length, which is why the facade lends exact lengths and the parity test checks guard bytes.

## References
- Brook code that implements it: src/kernel/src/strict_gpt_inventory.h (C++, also included by the bootloader), rust/shared/src/storage/partitions/StrictGptInventory.rs (Rust twin), rust/kernel/src/exports/StrictGptInventoryExports.rs and src/kernel/src/rust_facade/StrictGptInventory.h (the pointer boundary).
- The twin stays beside the C++ until the loader promotion in M3, because the bootloader shares the header; a permanent parity test (src/tests/rust_parity/strict_gpt_inventory) compares them.
- Specification: UEFI Specification, "GUID Partition Table (GPT) Disk Layout" (chapter on Protective MBR and GPT headers).
