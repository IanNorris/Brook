//! The geometry of a fresh BRKVOL data area, as a pure value: how many blocks, groups and inodes an
//! ext2 format over the area will use, and where its metadata sits. Rust twin of BrkvolExt2Plan in
//! src/kernel/src/brkvol_ext2_format.h (task #45). The format itself is in BrkvolExt2Format.rs.
//! Concept: docs/os-concepts/ext2-on-disk-layout.md.
#![forbid(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::{MaximumGroups, geometry_make, has_backup};
use brook_shared::file_systems::ext2::Ext2OnDiskLayout::{ClassicProfile, Ext2Format};
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2GroupCount::Ext2GroupCount;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;

/// Brook policy: a last group smaller than this many blocks is dropped rather than formatted.
pub const MinimumLastGroupBlocks: u64 = 256;
/// Brook policy: the smallest area that is formatted at all.
pub const MinimumVolumeBlocks: u64 = 64;
/// Brook policy: the most inodes one group may hold, so an inode table stays small.
pub const MaximumInodesPerGroup: u32 = 8192;
/// Blocks of each group's bitmaps: one block bitmap and one inode bitmap.
pub const GroupBitmapBlocks: u64 = 2;
/// The group-0 superblock block that precedes the descriptor table in a backup group.
pub const BackupSuperblockBlocks: u64 = 1;
/// Directories the formatter creates in group 0: the root and lost+found.
pub const DirectoryCount: u64 = 2;
/// Inodes below this number are reserved by the format; lost+found is the last of them.
pub const ReservedInodes: u32 = Ext2Format::FirstNonReservedInode;
/// The largest inode count a 32-bit inode number space can hold.
pub const MaximumTotalInodes: u64 = u32::MAX as u64;
/// Inode-table bytes per inode, for the inode table size of a group.
pub const InodeBytes: u32 = ClassicProfile::InodeBytes as u32;
/// Blocks per group, widened for the block arithmetic that follows.
pub const BlocksPerGroup: u64 = ClassicProfile::BlocksPerGroup as u64;
/// Blocks in the largest volume: the group limit times one group.
pub const MaximumVolumeBlocks: u64 = MaximumGroups.get() as u64 * BlocksPerGroup;
/// The block size as a count, for the arithmetic that divides byte totals into blocks. A literal so
/// cbindgen emits it for the C++ facade (it cannot evaluate the profile's cast); the assertion keeps it equal.
pub const BlockBytes: u64 = 4096;
const _: () = assert!(BlockBytes == ClassicProfile::BlockBytes as u64);

/// The formatted geometry of one BRKVOL data area. C++ lays out these five 32-bit fields in this
/// order, so the struct crosses the boundary unchanged.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BrkvolExt2Layout {
    pub blocks: Ext2BlockCount,
    pub groups: Ext2GroupCount,
    pub inodes_per_group: u32,
    pub inode_table_blocks: Ext2BlockCount,
    pub descriptor_blocks: Ext2BlockCount,
}

impl BrkvolExt2Layout {
    /// The all-zero layout, which is what a refused plan leaves behind before it fills in fields.
    pub const fn empty() -> Self {
        Self {
            blocks: Ext2BlockCount::new(0),
            groups: Ext2GroupCount::new(0),
            inodes_per_group: 0,
            inode_table_blocks: Ext2BlockCount::new(0),
            descriptor_blocks: Ext2BlockCount::new(0),
        }
    }
}

/// The plan's answer. The C++ plan writes its fields before some of its checks fail, so a refused
/// plan can still carry a partly filled layout; the facade hands both back unchanged.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BrkvolExt2PlanOutcome {
    pub layout: BrkvolExt2Layout,
    pub succeeded: bool,
}

const MaximumPlanBytes: usize = 256;
const _: () = assert!(size_of::<BrkvolExt2Layout>() <= MaximumPlanBytes);
const _: () = assert!(size_of::<BrkvolExt2PlanOutcome>() <= MaximumPlanBytes);

/// Chooses the largest admissible geometry that fits in `bytes`, with `inodes_per_group` inodes in
/// each group. The caller stores `layout.blocks * 4096` as the BRKVOL data size, so the ext2 size and
/// the volume size agree exactly.
pub fn plan(bytes: ByteCount, inodes_per_group: u32) -> BrkvolExt2PlanOutcome {
    let refused = |layout: BrkvolExt2Layout| BrkvolExt2PlanOutcome {
        layout,
        succeeded: false,
    };
    if inodes_per_group == 0
        || !inodes_per_group.is_multiple_of(ClassicProfile::InodesPerTableBlock)
        || inodes_per_group > MaximumInodesPerGroup
    {
        return refused(BrkvolExt2Layout::empty());
    }
    let mut blocks = bytes.get() / BlockBytes;
    if blocks > MaximumVolumeBlocks {
        blocks = MaximumVolumeBlocks;
    }
    // A short tail group is dropped, but only when there is a whole group before it.
    let tail = blocks % BlocksPerGroup;
    if tail != 0 && tail < MinimumLastGroupBlocks && blocks > BlocksPerGroup {
        blocks -= tail;
    }
    if blocks < MinimumVolumeBlocks {
        return refused(BrkvolExt2Layout::empty());
    }
    // At most MaximumVolumeBlocks here, so the conversion cannot fail; refused anyway if it does.
    let Ok(block_count) = u32::try_from(blocks) else {
        return refused(BrkvolExt2Layout::empty());
    };
    let Some(geometry) = geometry_make(Ext2BlockCount::new(block_count)) else {
        return refused(BrkvolExt2Layout::empty());
    };
    let mut layout = BrkvolExt2Layout {
        blocks: geometry.blocks,
        groups: geometry.groups,
        inodes_per_group,
        inode_table_blocks: Ext2BlockCount::new(0),
        descriptor_blocks: geometry.descriptor_blocks,
    };
    // Inode-table size: whole table blocks, at least one.
    let table_blocks = inodes_per_group * InodeBytes / ClassicProfile::BlockBytes as u32;
    let table_blocks = table_blocks.max(1);
    layout.inode_table_blocks = Ext2BlockCount::new(table_blocks);

    // Group 0 must hold its metadata plus the two directory blocks.
    let descriptor_blocks = u64::from(geometry.descriptor_blocks.get());
    let group_zero_blocks = blocks.min(BlocksPerGroup);
    let group_zero_metadata = BackupSuperblockBlocks
        + descriptor_blocks
        + GroupBitmapBlocks
        + u64::from(table_blocks)
        + DirectoryCount;
    if group_zero_metadata > group_zero_blocks {
        return refused(layout);
    }

    // The last group must hold at least its bitmaps and inode table.
    let last_group = Ext2GroupNumber::new(geometry.groups.get() - 1);
    let last_group_blocks = blocks - u64::from(last_group.get()) * BlocksPerGroup;
    let last_group_backup = if has_backup(last_group) {
        BackupSuperblockBlocks + descriptor_blocks
    } else {
        0
    };
    let last_group_metadata = last_group_backup + GroupBitmapBlocks + u64::from(table_blocks);
    if last_group_metadata >= last_group_blocks {
        return refused(layout);
    }
    BrkvolExt2PlanOutcome {
        layout,
        succeeded: true,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Inodes per group that the plan accepts in these tests: a whole number of table blocks.
    const TestInodesPerGroup: u32 = 1024;
    /// One group of blocks, as bytes, for tests that want exactly one group.
    const OneGroupBytes: u64 = BlocksPerGroup * BlockBytes;

    #[test]
    fn one_whole_group_is_planned() {
        let outcome = plan(ByteCount::new(OneGroupBytes), TestInodesPerGroup);
        assert!(outcome.succeeded);
        assert_eq!(outcome.layout.blocks.get(), BlocksPerGroup as u32);
        assert_eq!(outcome.layout.groups.get(), 1);
        assert_eq!(outcome.layout.descriptor_blocks.get(), 1);
    }

    #[test]
    fn inodes_must_be_whole_table_blocks() {
        let outcome = plan(ByteCount::new(OneGroupBytes), 1000);
        assert!(!outcome.succeeded);
        assert_eq!(outcome.layout, BrkvolExt2Layout::empty());
    }

    #[test]
    fn areas_below_the_minimum_are_refused_empty() {
        let outcome = plan(
            ByteCount::new((MinimumVolumeBlocks - 1) * BlockBytes),
            TestInodesPerGroup,
        );
        assert!(!outcome.succeeded);
        assert_eq!(outcome.layout, BrkvolExt2Layout::empty());
    }

    #[test]
    fn a_short_tail_group_is_dropped() {
        let bytes = (BlocksPerGroup + MinimumLastGroupBlocks - 1) * BlockBytes;
        let outcome = plan(ByteCount::new(bytes), TestInodesPerGroup);
        assert!(outcome.succeeded);
        assert_eq!(outcome.layout.blocks.get(), BlocksPerGroup as u32);
    }
}
