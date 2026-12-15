# ext2 on-disk layout

Status: outline. Filled in by port task(s): #43 (ext2_options.h), #44 (large_ext2_geometry.h), #45 (brkvol_ext2_format.h), #60 (cutover).

## What it is
To write: superblock, block groups, inode tables, extended inode timestamps and the option parser Brook uses to mount and format ext2.

## Why an OS cares
To write.

## Data layout or protocol
To cover: Superblock fields and feature flags; block-group descriptor and bitmap placement; inode size and the extra-field timestamp encoding (see src/kernel/src/ext2_extended_time.h); geometry limits for very large volumes; Brook's brkvol ext2 formatting rules.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
