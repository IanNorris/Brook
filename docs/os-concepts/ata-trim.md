# ATA TRIM and free-space discard

Status: written by port task #48 (SSD TRIM plans and ext2 free-run scan); the code moved to Rust behind C++ facades in task #60. The C++ callers (ahci_readonly, ahci_system_volume, usb_system, ssd_trim_log, usb_trim_batch) keep their call sites unchanged.

## What it is
TRIM (ATA DATA SET MANAGEMENT with the TRIM feature, command 0x06 in the FIS) tells an SSD that a range of logical sectors no longer holds data, so the drive can erase and reuse those flash cells. It is advice, not a write: a drive may ignore it, and a wrong range destroys data that the filesystem still uses. ext2 has no TRIM of its own; Brook finds free space by reading the group bitmaps and only then asks the drive to discard it.

## Why an OS cares
A TRIM over the wrong sectors is silent data loss, and a TRIM over metadata breaks the filesystem on the next mount. Brook therefore plans every TRIM as plain values before anything is submitted: the request is parsed, each range is checked against the partition and the reserved areas (the partition table, the superblock and group metadata), and the payload is packed into scratch blocks sized by the drive's IDENTIFY DEVICE limit.

## Data layout or protocol
**Trim range**: a 48-bit starting LBA and a sector count. Each entry packed into the payload is 8 bytes: the LBA in bytes 0 to 5 (little-endian), the count in bytes 6 and 7, with a count of at most 65535 sectors. A payload is one or more 512-byte blocks of such entries; the DATA SET MANAGEMENT command carries the block count in the sector-count register.

**IDENTIFY DEVICE limit**: the drive reports how many 512-byte blocks one TRIM may carry (word 105). TRIM is used only when the identify data is at least 512 bytes and word 169 bit 0 says the drive supports it; otherwise the limit is 0 and nothing is sent. A limit of 0 with support present means the drive names no limit, so Brook uses one block.

**ext2 free space**: the superblock (1024 bytes in), then the group descriptor table, then each group's block bitmap (one block, 4096 bytes). A group is admitted only when its descriptor and bitmap agree with the superblock counts. The scan runs in two passes: the first validates every group, the second emits the free runs that are at least the requested minimum. A dirty superblock, a count mismatch, or any unreadable structure stops the scan with no runs emitted.

**Request text**: an empty file means a dry run with the defaults. Otherwise the file is `run` or `dry-run`, optionally followed by a minimum and a maximum size in MiB (a maximum of 0 means the whole partition). A file that does not end in a newline is refused.

## How Brook does it
The Rust side is a set of plain step functions. Nothing in Rust calls back into C++: the C++ facade (`src/kernel/src/rust_facade/SsdTrimPlan.h` and `Ext2TrimPlan.h`) owns every read, emit and submit, and loops until Rust reports it has finished. This keeps each Rust function a pure function of its inputs, so the parity test can replay the same corpus against the golden.

Related code: `rust/kernel/src/storage/trim/` (ranges, requests, ATA plans, free runs, payloads) and `rust/kernel/src/file_systems/ext2/Ext2TrimGroup.rs` and `Ext2TrimScan.rs`. The two headers `src/kernel/src/ssd_trim_plan.h` and `src/kernel/src/ext2_trim_plan.h` now hold only the facade names. Their original C++ bodies live on as test-only reference copies in `src/tests/rust_parity/reference/` (namespace `brook::cpp_reference`), which the kernel never includes.
