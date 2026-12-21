//! One loaned initialized synthetic sector and an output-only array; byte spans by value.
#![deny(unsafe_code)]

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use crate::storage::partitions::MbrPartitions::{
    PartitionIoOutcome, partition_io_span, primary_partitions,
};
use brook_shared::storage::partitions::MbrLayout::{MbrEntryCount, MbrSectorBytes};
use brook_shared::units::{ByteCount::ByteCount, SectorCount::SectorCount};
use brook_shared::utilities::byte_order::ByteOrder::write_u64_le;

const PartitionRecordBytes: usize = 2 * size_of::<u64>();
const OutputCountOffset: usize = size_of::<u64>();
// Fixed ABI size for the four two-u64 records; cbindgen emits the literal.
pub const MbrPrimaryOutputBytes: usize = 64;
const _: () = assert!(MbrPrimaryOutputBytes == MbrEntryCount * PartitionRecordBytes);

/// # Safety
/// Non-null sector is a live allocation readable for its stated length of initialized bytes,
/// with no concurrent writes throughout the call. Non-null output is one live allocation valid
/// for its indicated length of exclusive writes, and the bytes may be uninitialized.
// SAFETY: the unique name is published; the facade supplies the sector and output-array loan
// contract. The existing checked boundary helpers are the only conversions.
// FACADE: src/kernel/src/rust_facade/MbrPartitions.h#MbrPartitions
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_mbr_partitions(
    sector: ForeignBytes,
    disk: SectorCount,
    mut output: ForeignBytesMut,
) -> i32 {
    if sector.length() != MbrSectorBytes
        || output.length() != MbrPrimaryOutputBytes
        || ForeignBoundary::disjoint(&sector, &output).is_err()
    {
        return 0;
    }
    // SAFETY: the facade supplies a readable initialized sector and exclusive output for this
    // call. Disjointness was checked above, the helpers check ranges and permit uninitialized
    // output. References borrow the two local loan parameters only.
    // FACADE: src/kernel/src/rust_facade/MbrPartitions.h#MbrPartitions
    let (Ok(sector), Ok(output)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&sector),
            ForeignBoundary::output_bytes(&mut output),
        )
    }) else {
        return 0;
    };
    let parsed = primary_partitions(sector, disk);
    // Only copy the originally completed prefix, even if the returned result is nonpositive.
    for (partition, destination) in parsed
        .written()
        .iter()
        .zip(output.chunks_exact_mut(PartitionRecordBytes))
    {
        let mut bytes = [0; PartitionRecordBytes];
        write_u64_le(&mut bytes, 0, partition.first.get());
        write_u64_le(&mut bytes, OutputCountOffset, partition.count.get());
        for (slot, byte) in destination.iter_mut().zip(bytes) {
            slot.write(byte);
        }
    }
    parsed.result
}

// SAFETY: only the attribute is unsafe, publishing a unique unmangled symbol. No pointers or
// retained state; same_output is a plain flag describing the original C++ reference alias case.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_partition_io_span(
    start: ByteCount,
    size: ByteCount,
    offset: ByteCount,
    requested: ByteCount,
    same_output: u8,
) -> PartitionIoOutcome {
    partition_io_span(start, size, offset, requested, same_output != 0)
}
