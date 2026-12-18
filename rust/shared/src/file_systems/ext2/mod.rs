//! FileSystems/Ext2: the ext2 on-disk layout, shared by the kernel's ext2 ports and, later, the
//! loader.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod Ext2Geometry;
#[allow(non_snake_case)]
pub mod Ext2OnDiskLayout;
