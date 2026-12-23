# ext2 on-disk layout

Status: "Data layout" and "Brook's classic profile" written by #95 (the shared layout module); "Extended timestamps" by #33 and "Brook tuning options" by #43. Still to fill: group geometry limits (#44), the brkvol format rules (#45). The cutover (#60) is done: the brkvol format and the TRIM scan run in Rust behind C++ facades.

## What it is
ext2 divides a volume into fixed-size blocks and the blocks into block groups. A 1024-byte superblock, always at byte 1024 of the volume, describes the whole volume; a table of group descriptors after it says where each group's block bitmap, inode bitmap and inode table are. Inodes describe files and directories; a directory's blocks hold a chain of variable-length directory entries. All integers are little-endian.

## Why an OS cares
Brook formats its encrypted data volume (brkvol) as ext2, mounts it, and scans its free-space bitmaps to TRIM an SSD. Each of these reads or writes the same structures, so one wrong offset corrupts a volume or discards live data.

## Data layout
Only the fields Brook reads or writes are listed. Offsets are bytes from the start of the structure; Brook's names are those of `brook_shared::file_systems::ext2::Ext2OnDiskLayout`.

Superblock (`struct ext2_super_block`, 1024 bytes; at byte 1024 of block 0 when blocks are larger than 1 KiB, and at byte 0 of the first block of each backup group):

| Offset | Width | Linux name | Brook name |
|---|---|---|---|
| 0 | 4 | `s_inodes_count` | `InodesCount` |
| 4 | 4 | `s_blocks_count` | `BlocksCount` |
| 8 | 4 | `s_r_blocks_count` | `ReservedBlocksCount` |
| 12 | 4 | `s_free_blocks_count` | `FreeBlocksCount` |
| 16 | 4 | `s_free_inodes_count` | `FreeInodesCount` |
| 20 | 4 | `s_first_data_block` | `FirstDataBlock` |
| 24 | 4 | `s_log_block_size` | `LogBlockSize` |
| 28 | 4 | `s_log_frag_size` | `LogFragmentSize` |
| 32 | 4 | `s_blocks_per_group` | `BlocksPerGroup` |
| 36 | 4 | `s_frags_per_group` | `FragmentsPerGroup` |
| 40 | 4 | `s_inodes_per_group` | `InodesPerGroup` |
| 44 | 4 | `s_mtime` | `MountTime` |
| 48 | 4 | `s_wtime` | `WriteTime` |
| 52 | 2 | `s_mnt_count` | `MountCount` |
| 54 | 2 | `s_max_mnt_count` | `MaximumMountCount` |
| 56 | 2 | `s_magic` | `Magic` |
| 58 | 2 | `s_state` | `State` |
| 60 | 2 | `s_errors` | `Errors` |
| 62 | 2 | `s_minor_rev_level` | `MinorRevisionLevel` |
| 64 | 4 | `s_lastcheck` | `LastCheckTime` |
| 68 | 4 | `s_checkinterval` | `CheckInterval` |
| 72 | 4 | `s_creator_os` | `CreatorOs` |
| 76 | 4 | `s_rev_level` | `RevisionLevel` |
| 80 | 2 | `s_def_resuid` | `DefaultReservedUserId` |
| 82 | 2 | `s_def_resgid` | `DefaultReservedGroupId` |
| 84 | 4 | `s_first_ino` | `FirstInode` |
| 88 | 2 | `s_inode_size` | `InodeSize` |
| 90 | 2 | `s_block_group_nr` | `BlockGroupNumber` |
| 92 | 4 | `s_feature_compat` | `FeatureCompatible` |
| 96 | 4 | `s_feature_incompat` | `FeatureIncompatible` |
| 100 | 4 | `s_feature_ro_compat` | `FeatureReadOnlyCompatible` |
| 104 | 16 | `s_uuid` | `Uuid` |
| 120 | 16 | `s_volume_name` | `VolumeName` |
| 206 | 2 | `s_reserved_gdt_blocks` | `ReservedDescriptorBlocks` |

Group descriptor (`struct ext2_group_desc`, 32 bytes; the table starts in the block after the superblock's):

| Offset | Width | Linux name | Brook name |
|---|---|---|---|
| 0 | 4 | `bg_block_bitmap` | `BlockBitmap` |
| 4 | 4 | `bg_inode_bitmap` | `InodeBitmap` |
| 8 | 4 | `bg_inode_table` | `InodeTable` |
| 12 | 2 | `bg_free_blocks_count` | `FreeBlocksCount` |
| 14 | 2 | `bg_free_inodes_count` | `FreeInodesCount` |
| 16 | 2 | `bg_used_dirs_count` | `UsedDirectoriesCount` |

Inode (`struct ext2_inode`, the classic 128 bytes; inode N is entry N - 1 of the inode tables):

| Offset | Width | Linux name | Brook name |
|---|---|---|---|
| 0 | 2 | `i_mode` | `Mode` |
| 4 | 4 | `i_size` | `Size` |
| 8 | 4 | `i_atime` | `AccessTime` |
| 12 | 4 | `i_ctime` | `ChangeTime` |
| 16 | 4 | `i_mtime` | `ModificationTime` |
| 26 | 2 | `i_links_count` | `LinksCount` |
| 28 | 4 | `i_blocks` (512-byte sectors, not blocks) | `SectorCount` |
| 40 | 4 | `i_block[0]` | `FirstBlock` |

Directory entry (`struct ext2_dir_entry_2`): an 8-byte header, then `name_len` name bytes, padded so that `rec_len` is a multiple of 4. A valid entry has 8 + `name_len` <= `rec_len` <= the bytes left in the block; the last entry's `rec_len` reaches the end of the block.

| Offset | Width | Linux name | Brook name |
|---|---|---|---|
| 0 | 4 | `inode` | `Inode` |
| 4 | 2 | `rec_len` | `RecordLength` |
| 6 | 1 | `name_len` | `NameLength` |
| 7 | 1 | `file_type` | `FileType` |
| 8 | `name_len` | `name` | `DirectoryEntryView::name` |

Format values: `s_magic` 0xEF53; `s_state` clean 1, errors detected 2; `s_errors` continue 1; `s_rev_level` dynamic 1; `s_creator_os` Linux 0; `s_max_mnt_count` 0xFFFF (never check by count); `s_feature_incompat` FILETYPE 0x2; `s_feature_ro_compat` SPARSE_SUPER 0x1 and LARGE_FILE 0x2; root inode 2; first non-reserved inode 11; directory `file_type` 2; `i_mode` directory type 0o040000.

## Brook's classic profile
Brook formats and admits one profile, what `mke2fs -t ext2 -b 4096 -I 128 -O none,filetype,sparse_super,large_file` produces: 4096-byte blocks (`s_log_block_size` 2, `s_log_frag_size` 2), 32768 blocks per group, 128-byte inodes, 32-byte descriptors, first data block 0 (the superblock sits inside block 0), no reserved descriptor blocks, and the feature words compatible 0, incompatible FILETYPE, read-only-compatible SPARSE_SUPER | LARGE_FILE. Its limits (group counts, minimum sizes) are Brook policy and belong to the geometry and format code, not to the layout.

The shared module keeps three things apart: `Ext2Format` (what ext2 defines), `ClassicProfile` (what Brook chose) and the structures. Each field is typed by its structure and value (`Field<Superblock, u16>`, block pointers as `Ext2BlockNumber`), and is read or written only through a view made once from exactly that structure's bytes, so no access can fail or hit the wrong structure. Views cover initialised bytes only: writers zero-fill a block and build in it, as the C++ does.

## Block groups and sparse superblocks
A volume is split into block groups of 32768 blocks; each group has a block bitmap, an inode bitmap, an inode table and its data blocks. The group descriptor table (one 32-byte descriptor per group) sits after the superblock. With `sparse_super`, only some groups keep a backup copy of the superblock and descriptor table: groups 0 and 1, and the groups whose numbers are powers of 3, 5 or 7. A backup copy takes the first block of its group, followed by the descriptor table. The data that survives a damaged primary superblock is therefore spread out, and a geometry check must skip those reserved blocks before it can call any block free. Brook's geometry (`Ext2Geometry`, task #44) derives group count and descriptor size from the block count, refuses more groups than Brook's policy limit, and computes each group's free range. The header check does not reconcile bitmaps or free counters; it only establishes that the metadata is local to its group.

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
- Brook code that implements it: the layout in `rust/shared/src/file_systems/ext2/Ext2OnDiskLayout.rs`, extended timestamps in `rust/kernel/src/file_systems/ext2/Ext2ExtendedTime.rs`, tuning options in `rust/kernel/src/file_systems/ext2/Ext2Options.rs`; geometry and formatting to be linked when #44 and #45 land.
- Specification: the Linux kernel's fs/ext2/ext2.h (the structures above), and its ext4 documentation, "Inode Timestamps" (Documentation/filesystems/ext4/inodes.rst), which ext2 inodes with an extra field follow.
