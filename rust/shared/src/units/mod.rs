//! Strong unit types: addresses, sizes, counts and times never travel as bare integers.
//! Rationale and rules: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod AddressArithmetic;
#[allow(non_snake_case)]
pub mod ByteCount;
#[allow(non_snake_case)]
pub mod Ext2BlockCount;
#[allow(non_snake_case)]
pub mod Ext2BlockNumber;
#[allow(non_snake_case)]
pub mod Ext2GroupCount;
#[allow(non_snake_case)]
pub mod Ext2GroupNumber;
#[allow(non_snake_case)]
pub mod LogicalBlockAddress;
#[allow(non_snake_case)]
pub mod Microseconds;
#[allow(non_snake_case)]
pub mod Milliseconds;
#[allow(non_snake_case)]
pub mod Nanoseconds;
#[allow(non_snake_case)]
pub mod PageCount;
#[allow(non_snake_case)]
pub mod PhysicalAddress;
#[allow(non_snake_case)]
pub mod SecondsSinceEpoch;
#[allow(non_snake_case)]
pub mod SectorCount;
#[allow(non_snake_case)]
pub mod TscTicks;
#[allow(non_snake_case)]
pub mod VideoMemoryPhysicalAddress;
#[allow(non_snake_case)]
pub mod VirtualAddress;
