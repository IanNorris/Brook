# ext2 on-disk layout

Status: outline, except "Extended timestamps" (written by #33) and "Brook tuning options" (#43). Filled in by port task(s): #43 (ext2_options.h), #44 (large_ext2_geometry.h), #45 (brkvol_ext2_format.h), #60 (cutover).

## What it is
To write: superblock, block groups, inode tables, extended inode timestamps and the option parser Brook uses to mount and format ext2.

## Why an OS cares
To write.

## Data layout or protocol
To cover: Superblock fields and feature flags; block-group descriptor and bitmap placement; inode size and the extra-field timestamp encoding (see src/kernel/src/ext2_extended_time.h); geometry limits for very large volumes; Brook's brkvol ext2 formatting rules.

## Extended timestamps
The classic inode stores each time (`i_atime`, `i_ctime`, `i_mtime`, and `i_crtime` where present) as one 32-bit field of seconds since 1970-01-01 UTC. Linux reads that field as **signed**, so it covers December 1901 to January 2038 (the "year 2038 problem").

Inodes larger than 128 bytes (256 is the usual size) have room after the classic 128-byte inode; `i_extra_isize` says how much of it is in use. Each time there gets a 32-bit `*_extra` field:

| Bits of `extra` | Meaning |
|---|---|
| 0-1 | epoch: adds `epoch * 2^32` seconds to the sign-extended base |
| 2-31 | nanoseconds, 0 to 999,999,999 |

So `seconds = (int32)base + epoch * 2^32`. With two epoch bits the range is -2^31 (1901-12-13) to 2^31 - 1 + 3 * 2^32 = 15,032,385,535 (2446-05-10). Encoding keeps the low 32 bits of the seconds as the base and stores how many 2^32 steps separate the value from that sign-extended base as the epoch.

Brook's conversion (`brook_kernel::file_systems::ext2::Ext2ExtendedTime`) is pure: it does not check that the inode really has the extra field, and it does no I/O. Decoding fails when the stored nanoseconds are 1,000,000,000 or more; encoding fails for seconds outside the range above or nanoseconds of a second or more, and then writes nothing.

## Brook tuning options
Not part of the on-disk format: Brook's ext2 driver reads a few tuning values at mount time, each a short decimal from QEMU fw_cfg (`opt/...`) or from a marker file in the initrd's /etc written with `echo`: the write-behind size in MiB (0 to 16, default off), the write-behind age in milliseconds (250 to 10000, default 1000), the stacked auto-sync operation count (1 to 65536, default 4096), and the sequential-read mode (0 to 2, default 2). A value is accepted only if, after dropping one trailing newline, it is one to five ASCII digits and inside its range; anything else, including a second newline, a sign or a space, gives the default. The parser (`brook_kernel::file_systems::ext2::Ext2Options`) only sees the bytes and their length: the text is not NUL-terminated.

- The base is signed. Reading it as unsigned moves every pre-1970 timestamp 136 years into the future.
- A 128-byte inode, or one whose `i_extra_isize` does not reach a given `*_extra` field, has no extra field for that time; the seconds field alone is then the whole time.

## References
- Brook code that implements it: extended timestamps in `rust/kernel/src/file_systems/ext2/Ext2ExtendedTime.rs`, tuning options in `rust/kernel/src/file_systems/ext2/Ext2Options.rs`; the rest to be linked when the port tasks land.
- Specification: the Linux kernel's ext4 documentation, "Inode Timestamps" (Documentation/filesystems/ext4/inodes.rst), which ext2 inodes with an extra field follow.
