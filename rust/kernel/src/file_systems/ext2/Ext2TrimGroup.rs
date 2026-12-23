//! The per-group half of an ext2 TRIM plan: the blocks a group keeps for its own metadata (backup
//! superblock and descriptor table, bitmaps, inode table), which TRIM must never discard, and the
//! group's free count checked against both bitmaps. Rust twin of Ext2TrimValidateGroup in
//! src/kernel/src/ext2_trim_plan.h (task #48). Concept: docs/os-concepts/ata-trim.md, and the layout
//! in docs/os-concepts/ext2-on-disk-layout.md.
#![forbid(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::{
    Ext2Geometry, group_bounds, group_descriptor_valid,
};
use brook_shared::file_systems::ext2::Ext2OnDiskLayout::{
    ClassicProfile, GroupDescriptor, StructureView,
};
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2BlockNumber::Ext2BlockNumber;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;
use brook_shared::units::SectorCount::SectorCount;

use crate::storage::trim::TrimFreeRuns::count_free;
use crate::storage::trim::TrimRange::{TrimRange, WholeDevice};

/// Reserved ranges one group can hold: its backup area, its two bitmaps, and its inode table.
pub const MaximumReservedRanges: usize = 4;
/// A group's bitmap is one block: one bit per block of the group.
pub const BitmapBytes: usize = ClassicProfile::BlockBytes;
/// Blocks per group, as a count for the arithmetic below.
const GroupBlocks: u64 = ClassicProfile::BlocksPerGroup as u64;
/// Bits in a bitmap byte: block n of a bitmap is bit n % 8 of byte n / 8.
const BitsPerByte: u64 = 8;
/// Inode-table blocks needed for `inodes`: whole inodes-per-table-block counts only.
const InodesPerTableBlock: u32 = ClassicProfile::InodesPerTableBlock;

/// The result of checking one group: its reserved ranges and its free block count.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2TrimGroup {
    pub reserved: [TrimRange; MaximumReservedRanges],
    pub reserved_count: u32,
    pub free_blocks: u32,
}

const MaximumPlanBytes: usize = 256;
const _: () = assert!(size_of::<Ext2TrimGroup>() <= MaximumPlanBytes);

impl Ext2TrimGroup {
    /// A group with nothing reserved and no free blocks: what a refused check leaves behind.
    pub const fn empty() -> Self {
        Self {
            reserved: [TrimRange::new(0, 0); MaximumReservedRanges],
            reserved_count: 0,
            free_blocks: 0,
        }
    }

    /// The reserved ranges actually filled, as optional ranges for `TrimRange::allowed`.
    pub fn reserved_ranges(&self) -> impl Iterator<Item = Option<TrimRange>> + '_ {
        let count = usize::try_from(self.reserved_count).unwrap_or(0);
        self.reserved.iter().take(count).map(|range| Some(*range))
    }
}

/// Marks `count` blocks from `block` as reserved, if every one is allocated in both bitmaps. The
/// `reserved` slot must be free (count below the maximum). None on any mismatch.
fn reserve(
    result: &mut Ext2TrimGroup,
    partition: TrimRange,
    group_begin: Ext2BlockNumber,
    bitmaps: (&[u8], &[u8]),
    block: Ext2BlockNumber,
    count: Ext2BlockCount,
) -> Option<()> {
    let first_index = u64::from(block.get()).checked_sub(u64::from(group_begin.get()))?;
    let end_index = first_index.checked_add(u64::from(count.get()))?;
    for index in first_index..end_index {
        let byte = usize::try_from(index / BitsPerByte).ok()?;
        let mask = 1u8 << (index % BitsPerByte);
        let disk = *bitmaps.0.get(byte)?;
        let cached = *bitmaps.1.get(byte)?;
        if disk & cached & mask == 0 {
            return None;
        }
    }
    let slot = usize::try_from(result.reserved_count).ok()?;
    let first_sector = partition.lba.checked_add(SectorCount::new(
        u64::from(block.get()).checked_mul(ClassicProfile::SectorsPerBlock.get())?,
    ))?;
    let sectors = SectorCount::new(
        u64::from(count.get()).checked_mul(ClassicProfile::SectorsPerBlock.get())?,
    );
    *result.reserved.get_mut(slot)? = TrimRange {
        lba: first_sector,
        sectors,
    };
    result.reserved_count = result.reserved_count.checked_add(1)?;
    Some(())
}

/// Checks one group of a classic ext2 partition against its descriptor and both bitmaps (`disk` and
/// `cached` are the same length, one block). None when the partition, the descriptor, or any
/// metadata block is not what the admitted profile allows, or the free count disagrees with a
/// bitmap. The result is only returned complete.
pub fn validate_group(
    geometry: Ext2Geometry,
    partition: TrimRange,
    group: Ext2GroupNumber,
    inodes_per_group: u32,
    descriptor: &[u8],
    disk: &[u8],
    cached: &[u8],
) -> Option<Ext2TrimGroup> {
    if disk.len() != BitmapBytes || cached.len() != BitmapBytes {
        return None;
    }
    let whole_sectors =
        u64::from(geometry.blocks.get()).checked_mul(ClassicProfile::SectorsPerBlock.get())?;
    if partition.sectors != SectorCount::new(whole_sectors)
        || !partition.inside(WholeDevice)
        || !group_descriptor_valid(geometry, group, inodes_per_group, descriptor)
    {
        return None;
    }
    let (first, end) = group_bounds(geometry, group)?;
    let view = StructureView::<GroupDescriptor>::new(descriptor)?;
    let group_begin =
        Ext2BlockNumber::new(u32::try_from(u64::from(group.get()).checked_mul(GroupBlocks)?).ok()?);
    let bitmaps = (disk, cached);
    let mut result = Ext2TrimGroup::empty();
    if first > group_begin {
        let backup = Ext2BlockCount::new(first.get().checked_sub(group_begin.get())?);
        reserve(
            &mut result,
            partition,
            group_begin,
            bitmaps,
            group_begin,
            backup,
        )?;
    }
    let block_bitmap = view.get(GroupDescriptor::BlockBitmap);
    let inode_bitmap = view.get(GroupDescriptor::InodeBitmap);
    let inode_table = view.get(GroupDescriptor::InodeTable);
    let table_blocks = Ext2BlockCount::new(inodes_per_group / InodesPerTableBlock);
    reserve(
        &mut result,
        partition,
        group_begin,
        bitmaps,
        block_bitmap,
        Ext2BlockCount::new(1),
    )?;
    reserve(
        &mut result,
        partition,
        group_begin,
        bitmaps,
        inode_bitmap,
        Ext2BlockCount::new(1),
    )?;
    reserve(
        &mut result,
        partition,
        group_begin,
        bitmaps,
        inode_table,
        table_blocks,
    )?;

    let blocks = end.get().checked_sub(group_begin.get())?;
    result.free_blocks = u32::from(view.get(GroupDescriptor::FreeBlocksCount));
    if count_free(disk, blocks)? != result.free_blocks
        || count_free(cached, blocks)? != result.free_blocks
    {
        return None;
    }
    Some(result)
}

#[cfg(test)]
mod tests {
    use super::*;
    use brook_shared::file_systems::ext2::Ext2Geometry::geometry_make;

    #[test]
    fn empty_result_reserves_nothing() {
        let empty = Ext2TrimGroup::empty();
        assert_eq!(empty.reserved_count, 0);
        assert_eq!(empty.reserved_ranges().count(), 0);
    }

    #[test]
    fn bitmaps_are_one_block_and_the_one_group_geometry_is_admitted() {
        assert_eq!(BitmapBytes, 4096);
        assert!(
            geometry_make(Ext2BlockCount::new(32_768)).is_some_and(|geometry| {
                validate_group(
                    geometry,
                    TrimRange::new(2048, 32_768 * 8),
                    Ext2GroupNumber::new(0),
                    32,
                    &[0; 32],
                    &[0; BitmapBytes],
                    &[0; BitmapBytes],
                )
                .is_none()
            })
        );
    }

    /// 256 inodes per group (what CryptVolFormat makes) is an eight-block table: all of it is reserved.
    #[test]
    fn every_inode_table_block_is_reserved_and_must_be_allocated() {
        const Inodes: u32 = 256;
        let mut descriptor = [0u8; 32];
        descriptor[0] = 2;
        descriptor[4] = 3;
        descriptor[8] = 4;
        let free = 32_768u32 - 12;
        descriptor[12..14].copy_from_slice(&(free as u16).to_le_bytes());
        let mut bitmap = [0u8; BitmapBytes];
        bitmap[0] = 0xff;
        bitmap[1] = 0x0f;
        let check = |bitmap: &[u8]| {
            validate_group(
                geometry_make(Ext2BlockCount::new(32_768))?,
                TrimRange::new(2048, 32_768 * 8),
                Ext2GroupNumber::new(0),
                Inodes,
                &descriptor,
                bitmap,
                bitmap,
            )
        };
        let plan = check(&bitmap);
        assert_eq!(plan.map(|plan| plan.reserved_count), Some(4));
        assert_eq!(
            plan.map(|plan| plan.reserved[3]),
            Some(TrimRange::new(2048 + 4 * 8, 8 * 8))
        );
        // The table's last block is free and another block allocated, so the free count still agrees.
        bitmap[1] = 0x17;
        assert_eq!(check(&bitmap), None);
    }
}
