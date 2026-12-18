//! Geometry of a prospective direct-partition ext2 store, and the gate that admits its superblock
//! and descriptors: the Rust twin of src/kernel/src/large_ext2_geometry.h (task #44). The C++ header
//! stays until M3 because the bootloader includes it, so the two must agree (parity test
//! src/tests/rust_parity/large_ext2_geometry).
//! The gate is a format and identity check, not a consistency check. It does not admit or mount a
//! device: the caller verifies device selection and partition size, and bitmap or inode-table
//! placement and cross-group ownership are not checked here.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md.
#![forbid(unsafe_code)]

use crate::units::ByteCount::ByteCount;
use crate::units::Ext2BlockCount::Ext2BlockCount;
use crate::units::Ext2BlockNumber::Ext2BlockNumber;
use crate::units::Ext2GroupCount::Ext2GroupCount;
use crate::units::Ext2GroupNumber::Ext2GroupNumber;

use super::Ext2OnDiskLayout::{
    ClassicProfile, Ext2Format, GroupDescriptor, IdentifierBytes, StructureView, Superblock,
};

/// Brook policy, not an ext2 limit: the most groups a store may have. It bounds the descriptor table
/// that the loader and the kernel hold in memory, so a larger store is refused rather than mapped.
pub const MaximumGroups: Ext2GroupCount = Ext2GroupCount::new(4096);

/// Descriptor table bytes for `MaximumGroups` groups.
pub const MaximumDescriptorBytes: ByteCount =
    ByteCount::new(MaximumGroups.get() as u64 * ClassicProfile::DescriptorBytes as u64);

/// Most inodes one group may declare. An inode bitmap is one block, so it has one bit per inode
/// the block holds, which is `ClassicProfile::BlocksPerGroup`.
pub const MaximumInodesPerGroup: u32 = ClassicProfile::BlocksPerGroup;

/// Groups 0 and 1 always carry a backup superblock and descriptor copy (sparse_super).
const AlwaysBackupGroups: u32 = 2;

/// sparse_super: the other groups with backups are the powers of these primes.
const SparseBackupPrimes: [u32; 3] = [3, 5, 7];

/// A backup superblock occupies the first block of its group, before the descriptor copy.
const BackupSuperblockBlocks: u64 = 1;

/// The geometry of a store, as the ext2 format derives it from its block count.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2Geometry {
    pub blocks: Ext2BlockCount,
    pub groups: Ext2GroupCount,
    pub descriptor_bytes: ByteCount,
    pub descriptor_blocks: Ext2BlockCount,
}

/// What a superblock classification concluded. The values follow the C++ enum order.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ext2HeaderState {
    Invalid = 0,
    NeedsCheck = 1,
    Clean = 2,
}

/// The geometry of a store of `blocks` blocks. None when there are no blocks or more groups than
/// `MaximumGroups`.
pub fn geometry_make(blocks: Ext2BlockCount) -> Option<Ext2Geometry> {
    if blocks.get() == 0 {
        return None;
    }
    let groups = u64::from(blocks.get()).div_ceil(u64::from(ClassicProfile::BlocksPerGroup));
    if groups > u64::from(MaximumGroups.get()) {
        return None;
    }
    // At most MaximumGroups here, so the table size cannot overflow; checked anyway.
    let groups = u32::try_from(groups).ok()?;
    let descriptor_bytes = u64::from(groups).checked_mul(ClassicProfile::DescriptorBytes as u64)?;
    let descriptor_blocks = descriptor_bytes.div_ceil(ClassicProfile::BlockSize.get());
    Some(Ext2Geometry {
        blocks,
        groups: Ext2GroupCount::new(groups),
        descriptor_bytes: ByteCount::new(descriptor_bytes),
        descriptor_blocks: Ext2BlockCount::new(u32::try_from(descriptor_blocks).ok()?),
    })
}

/// True when group `group` holds a backup superblock and descriptor copy (sparse_super): groups 0
/// and 1, and groups that are powers of 3, 5 or 7.
pub fn has_backup(group: Ext2GroupNumber) -> bool {
    if group.get() < AlwaysBackupGroups {
        return true;
    }
    SparseBackupPrimes.iter().any(|&prime| {
        let mut remaining = group.get();
        // Dividing out the prime terminates: the value strictly shrinks each time it divides.
        while remaining > 1 && remaining.is_multiple_of(prime) {
            remaining /= prime;
        }
        remaining == 1
    })
}

/// The blocks `[first, end)` of group `group` that are free for the store's own use: after the
/// group's backup superblock and descriptor copy, and before the end of the volume. None when the
/// geometry is not one `geometry_make` produces, the group is out of range, or nothing is left.
pub fn group_bounds(
    geometry: Ext2Geometry,
    group: Ext2GroupNumber,
) -> Option<(Ext2BlockNumber, Ext2BlockNumber)> {
    if geometry_make(geometry.blocks)? != geometry || group.get() >= geometry.groups.get() {
        return None;
    }
    // Groups are below MaximumGroups and each spans BlocksPerGroup blocks, so this cannot overflow.
    let begin = u64::from(group.get()).checked_mul(u64::from(ClassicProfile::BlocksPerGroup))?;
    let group_end = begin.checked_add(u64::from(ClassicProfile::BlocksPerGroup))?;
    let end = group_end.min(u64::from(geometry.blocks.get()));
    let reserved = if has_backup(group) {
        BackupSuperblockBlocks + u64::from(geometry.descriptor_blocks.get())
    } else {
        0
    };
    let first = begin.checked_add(reserved)?;
    if first >= end {
        return None;
    }
    Some((
        Ext2BlockNumber::new(u32::try_from(first).ok()?),
        Ext2BlockNumber::new(u32::try_from(end).ok()?),
    ))
}

/// Classifies a superblock by its format and identity. `superblock` must be exactly one superblock
/// and `expected_uuid` the 16-byte identity the caller already trusts; `expected_bytes` is the size
/// of the partition, which must equal the volume's byte size. Returns the state and, for a
/// classified store, its geometry; a refused superblock gives `Invalid` and no geometry.
pub fn classify_header(
    superblock: &[u8],
    expected_bytes: ByteCount,
    expected_uuid: &[u8],
) -> (Ext2HeaderState, Option<Ext2Geometry>) {
    let invalid = (Ext2HeaderState::Invalid, None);
    let Some(view) = StructureView::<Superblock>::new(superblock) else {
        return invalid;
    };
    let Ok(expected_uuid) = <&[u8; IdentifierBytes]>::try_from(expected_uuid) else {
        return invalid;
    };
    if expected_bytes.get() == 0 || expected_uuid.iter().all(|&byte| byte == 0) {
        return invalid;
    }
    if !admits_format(&view) || view.get(Superblock::Uuid) != *expected_uuid {
        return invalid;
    }
    let blocks = Ext2BlockCount::new(view.get(Superblock::BlocksCount));
    let inodes = view.get(Superblock::InodesCount);
    let inodes_per_group = view.get(Superblock::InodesPerGroup);
    let Some(geometry) = geometry_make(blocks) else {
        return invalid;
    };
    let size_matches = u64::from(blocks.get()).checked_mul(ClassicProfile::BlockSize.get())
        == Some(expected_bytes.get());
    let counts_fit = view.get(Superblock::FreeBlocksCount) <= blocks.get()
        && view.get(Superblock::FreeInodesCount) <= inodes;
    let groups_hold_inodes = u64::from(inodes_per_group)
        .checked_mul(u64::from(geometry.groups.get()))
        == Some(u64::from(inodes));
    let inodes_per_group_admitted = inodes_per_group != 0
        && inodes_per_group <= MaximumInodesPerGroup
        && inodes_per_group.is_multiple_of(ClassicProfile::InodesPerTableBlock);
    if !size_matches
        || !counts_fit
        || !inodes_per_group_admitted
        || inodes < Ext2Format::FirstNonReservedInode
        || !groups_hold_inodes
    {
        return invalid;
    }
    let state = if view.get(Superblock::State) == Ext2Format::StateClean {
        Ext2HeaderState::Clean
    } else {
        Ext2HeaderState::NeedsCheck
    };
    (state, Some(geometry))
}

/// The format, feature and identity fields of a superblock that the classic profile admits. The
/// reserved-block and feature words are compared exactly: Brook admits one profile.
fn admits_format(view: &StructureView<'_, Superblock>) -> bool {
    let features = ClassicProfile::AdmittedFeatures;
    let state_has_only_known_bits =
        (view.get(Superblock::State) & !Ext2Format::StateKnownBits) == 0;
    view.get(Superblock::Magic) == Ext2Format::Magic
        && state_has_only_known_bits
        && view.get(Superblock::CreatorOs) == Ext2Format::CreatorOsLinux
        && view.get(Superblock::RevisionLevel) == Ext2Format::RevisionDynamic
        && view.get(Superblock::FirstInode) == Ext2Format::FirstNonReservedInode
        && usize::from(view.get(Superblock::InodeSize)) == ClassicProfile::InodeBytes
        && view.get(Superblock::BlockGroupNumber) == 0
        && view.get(Superblock::ReservedBlocksCount) == 0
        && view.get(Superblock::ReservedDescriptorBlocks)
            == ClassicProfile::ReservedDescriptorBlocks
        && view.get(Superblock::FirstDataBlock) == ClassicProfile::FirstDataBlock
        && view.get(Superblock::LogBlockSize) == ClassicProfile::LogBlockSize
        && view.get(Superblock::LogFragmentSize) == ClassicProfile::LogFragmentSize
        && view.get(Superblock::BlocksPerGroup) == ClassicProfile::BlocksPerGroup
        && view.get(Superblock::FragmentsPerGroup) == ClassicProfile::BlocksPerGroup
        && view.get(Superblock::FeatureCompatible) == features.compatible
        && view.get(Superblock::FeatureIncompatible) == features.incompatible
        && view.get(Superblock::FeatureReadOnlyCompatible) == features.read_only_compatible
}

/// True when a group descriptor of `descriptor` (exactly one 32-byte descriptor) is consistent
/// with `geometry` and `inodes_per_group`: its bitmaps and inode table lie in the group's free
/// blocks, the bitmaps differ, the table fits, and the free counters are bounded. Bitmap contents
/// and cross-group ownership are not checked, and the free counters are not reconciled.
pub fn group_descriptor_valid(
    geometry: Ext2Geometry,
    group: Ext2GroupNumber,
    inodes_per_group: u32,
    descriptor: &[u8],
) -> bool {
    let Some(view) = StructureView::<GroupDescriptor>::new(descriptor) else {
        return false;
    };
    if inodes_per_group == 0
        || inodes_per_group > MaximumInodesPerGroup
        || !inodes_per_group.is_multiple_of(ClassicProfile::InodesPerTableBlock)
    {
        return false;
    }
    let Some((first, end)) = group_bounds(geometry, group) else {
        return false;
    };
    let block_map = view.get(GroupDescriptor::BlockBitmap);
    let inode_map = view.get(GroupDescriptor::InodeBitmap);
    let table = view.get(GroupDescriptor::InodeTable);
    let table_blocks = u64::from(inodes_per_group.div_ceil(ClassicProfile::InodesPerTableBlock));
    // The table is in the group and fits before its end, so the room left after it is at least one
    // block; saturating keeps the subtraction total even for a malformed descriptor.
    let room_after_table = u64::from(end.get()).saturating_sub(u64::from(table.get()));
    let table_start = u64::from(table.get());
    let table_end = table_start + table_blocks;
    let in_table = |block: Ext2BlockNumber| {
        u64::from(block.get()) >= table_start && u64::from(block.get()) < table_end
    };
    let in_group = |block: Ext2BlockNumber| block >= first && block < end;
    if !in_group(block_map)
        || !in_group(inode_map)
        || block_map == inode_map
        || !in_group(table)
        || table_blocks > room_after_table
        || in_table(block_map)
        || in_table(inode_map)
    {
        return false;
    }
    // The group's own blocks start at begin; the free counter may not exceed what the group holds.
    let begin = u64::from(group.get()).saturating_mul(u64::from(ClassicProfile::BlocksPerGroup));
    let room_in_group = u64::from(end.get()).saturating_sub(begin);
    u64::from(view.get(GroupDescriptor::FreeBlocksCount)) <= room_in_group
        && u32::from(view.get(GroupDescriptor::FreeInodesCount)) <= inodes_per_group
        && u32::from(view.get(GroupDescriptor::UsedDirectoriesCount)) <= inodes_per_group
}

#[cfg(test)]
mod tests {
    use super::super::Ext2OnDiskLayout::{Ext2Structure, Field, FieldValue, StructureViewMut};
    use super::*;

    const GroupBlocks: u32 = ClassicProfile::BlocksPerGroup;
    const SampleUuid: [u8; IdentifierBytes] = [7; IdentifierBytes];
    const TwoGroupBlocks: u32 = 2 * GroupBlocks;
    // Three groups, the last one short: the layout a store with a partial tail group has.
    const PartialThreeGroupBlocks: u32 = 2 * GroupBlocks + 1000;
    const SampleInodesPerGroup: u32 = ClassicProfile::InodesPerTableBlock;
    // What a helper returns when its input is refused; a test that gets it fails its assertion.
    const ZeroGeometry: Ext2Geometry = Ext2Geometry {
        blocks: Ext2BlockCount::new(0),
        groups: Ext2GroupCount::new(0),
        descriptor_bytes: ByteCount::new(0),
        descriptor_blocks: Ext2BlockCount::new(0),
    };

    fn blocks(count: u32) -> Ext2BlockCount {
        Ext2BlockCount::new(count)
    }

    fn group(number: u32) -> Ext2GroupNumber {
        Ext2GroupNumber::new(number)
    }

    fn geometry_of(count: u32) -> Ext2Geometry {
        geometry_make(blocks(count)).unwrap_or(ZeroGeometry)
    }

    // Writes one field through the layout's typed view. The arrays are exactly one structure, so
    // the view exists; were it not, the test's own assertions would fail on the unwritten bytes.
    fn set_field<S: Ext2Structure, V: FieldValue>(bytes: &mut [u8], field: Field<S, V>, value: V) {
        if let Some(mut view) = StructureViewMut::<S>::new(bytes) {
            view.put(field, value);
        }
    }

    // A superblock that passes every check in classify_header, built through the layout's typed
    // fields so no offset appears here.
    fn valid_superblock(
        block_count: u32,
        inodes_per_group: u32,
    ) -> [u8; Ext2Format::SuperblockBytes] {
        let groups = geometry_of(block_count).groups.get();
        let features = ClassicProfile::AdmittedFeatures;
        let mut bytes = [0u8; Ext2Format::SuperblockBytes];
        set_field(&mut bytes, Superblock::Magic, Ext2Format::Magic);
        set_field(&mut bytes, Superblock::State, Ext2Format::StateClean);
        set_field(&mut bytes, Superblock::BlocksCount, block_count);
        set_field(
            &mut bytes,
            Superblock::InodesCount,
            inodes_per_group * groups,
        );
        set_field(&mut bytes, Superblock::InodesPerGroup, inodes_per_group);
        set_field(
            &mut bytes,
            Superblock::BlocksPerGroup,
            ClassicProfile::BlocksPerGroup,
        );
        set_field(
            &mut bytes,
            Superblock::FragmentsPerGroup,
            ClassicProfile::BlocksPerGroup,
        );
        set_field(
            &mut bytes,
            Superblock::LogBlockSize,
            ClassicProfile::LogBlockSize,
        );
        set_field(
            &mut bytes,
            Superblock::LogFragmentSize,
            ClassicProfile::LogFragmentSize,
        );
        set_field(
            &mut bytes,
            Superblock::FirstDataBlock,
            ClassicProfile::FirstDataBlock,
        );
        set_field(
            &mut bytes,
            Superblock::CreatorOs,
            Ext2Format::CreatorOsLinux,
        );
        set_field(
            &mut bytes,
            Superblock::RevisionLevel,
            Ext2Format::RevisionDynamic,
        );
        set_field(
            &mut bytes,
            Superblock::FirstInode,
            Ext2Format::FirstNonReservedInode,
        );
        set_field(
            &mut bytes,
            Superblock::InodeSize,
            ClassicProfile::InodeBytes as u16,
        );
        set_field(
            &mut bytes,
            Superblock::FeatureCompatible,
            features.compatible,
        );
        set_field(
            &mut bytes,
            Superblock::FeatureIncompatible,
            features.incompatible,
        );
        set_field(
            &mut bytes,
            Superblock::FeatureReadOnlyCompatible,
            features.read_only_compatible,
        );
        set_field(
            &mut bytes,
            Superblock::ReservedDescriptorBlocks,
            ClassicProfile::ReservedDescriptorBlocks,
        );
        set_field(&mut bytes, Superblock::Uuid, SampleUuid);
        bytes
    }

    fn sample_expected_bytes(block_count: u32) -> ByteCount {
        ByteCount::new(u64::from(block_count) * ClassicProfile::BlockSize.get())
    }

    #[test]
    fn maximum_descriptor_bytes_is_the_table_for_maximum_groups() {
        assert_eq!(MaximumDescriptorBytes.get(), 4096 * 32);
    }

    #[test]
    fn geometry_make_derives_groups_and_descriptor_blocks() {
        let one = geometry_of(1);
        assert_eq!(one.groups.get(), 1);
        assert_eq!(one.descriptor_bytes.get(), 32);
        assert_eq!(one.descriptor_blocks.get(), 1);
        assert_eq!(geometry_of(GroupBlocks).groups.get(), 1);
        assert_eq!(geometry_of(GroupBlocks + 1).groups.get(), 2);
    }

    #[test]
    fn geometry_make_refuses_zero_blocks_and_too_many_groups() {
        assert_eq!(geometry_make(blocks(0)), None);
        let largest = MaximumGroups.get() * GroupBlocks;
        let at_limit = geometry_of(largest);
        assert_eq!(at_limit.groups.get(), MaximumGroups.get());
        assert_eq!(at_limit.descriptor_bytes, MaximumDescriptorBytes);
        assert_eq!(geometry_make(blocks(largest + 1)), None);
    }

    #[test]
    fn has_backup_follows_sparse_super() {
        for backed in [0, 1, 3, 5, 7, 9, 25, 27, 49, 81, 125] {
            assert!(has_backup(group(backed)), "group {backed}");
        }
        for unbacked in [2, 4, 6, 8, 10, 11, 15, 16, 18, 21, 26] {
            assert!(!has_backup(group(unbacked)), "group {unbacked}");
        }
    }

    #[test]
    fn group_bounds_skip_the_backup_and_descriptor_copy() {
        let geometry = geometry_of(PartialThreeGroupBlocks);
        let first_group = group_bounds(geometry, group(0));
        assert_eq!(
            first_group,
            Some((Ext2BlockNumber::new(2), Ext2BlockNumber::new(GroupBlocks)))
        );
        let second = group_bounds(geometry, group(1));
        assert_eq!(second.map(|bounds| bounds.0.get()), Some(GroupBlocks + 2));
        let tail = group_bounds(geometry, group(2));
        assert_eq!(
            tail,
            Some((
                Ext2BlockNumber::new(2 * GroupBlocks),
                Ext2BlockNumber::new(PartialThreeGroupBlocks)
            ))
        );
    }

    #[test]
    fn group_bounds_refuse_out_of_range_and_inconsistent_geometry() {
        let geometry = geometry_of(PartialThreeGroupBlocks);
        assert_eq!(group_bounds(geometry, group(3)), None);
        let mut skewed = geometry;
        skewed.descriptor_blocks = blocks(2);
        assert_eq!(group_bounds(skewed, group(0)), None);
    }

    #[test]
    fn classify_header_admits_a_matching_superblock() {
        let bytes = valid_superblock(TwoGroupBlocks, SampleInodesPerGroup);
        let (state, geometry) =
            classify_header(&bytes, sample_expected_bytes(TwoGroupBlocks), &SampleUuid);
        assert_eq!(state, Ext2HeaderState::Clean);
        assert_eq!(geometry, Some(geometry_of(TwoGroupBlocks)));
    }

    #[test]
    fn classify_header_reports_unclean_state_as_needs_check() {
        let mut bytes = valid_superblock(TwoGroupBlocks, SampleInodesPerGroup);
        set_field(
            &mut bytes,
            Superblock::State,
            Ext2Format::StateErrorsDetected,
        );
        let (state, geometry) =
            classify_header(&bytes, sample_expected_bytes(TwoGroupBlocks), &SampleUuid);
        assert_eq!(state, Ext2HeaderState::NeedsCheck);
        assert!(geometry.is_some());
    }

    #[test]
    fn classify_header_refuses_each_mismatch() {
        let bytes = valid_superblock(TwoGroupBlocks, SampleInodesPerGroup);
        let expected = sample_expected_bytes(TwoGroupBlocks);
        let refused = (Ext2HeaderState::Invalid, None);
        assert_eq!(
            classify_header(&bytes[..1023], expected, &SampleUuid),
            refused
        );
        assert_eq!(
            classify_header(&bytes, expected, &SampleUuid[..15]),
            refused
        );
        assert_eq!(
            classify_header(&bytes, expected, &[0; IdentifierBytes]),
            refused
        );
        assert_eq!(
            classify_header(&bytes, ByteCount::new(0), &SampleUuid),
            refused
        );
        assert_eq!(
            classify_header(&bytes, sample_expected_bytes(GroupBlocks), &SampleUuid),
            refused
        );
        let other_uuid = [9u8; IdentifierBytes];
        assert_eq!(classify_header(&bytes, expected, &other_uuid), refused);
        let mut bad_magic = bytes;
        set_field(&mut bad_magic, Superblock::Magic, 0);
        assert_eq!(classify_header(&bad_magic, expected, &SampleUuid), refused);
    }

    #[test]
    fn classify_header_refuses_inode_layout_that_does_not_fit_the_groups() {
        let mut bytes = valid_superblock(TwoGroupBlocks, SampleInodesPerGroup);
        set_field(&mut bytes, Superblock::InodesCount, SampleInodesPerGroup);
        let expected = sample_expected_bytes(TwoGroupBlocks);
        assert_eq!(
            classify_header(&bytes, expected, &SampleUuid),
            (Ext2HeaderState::Invalid, None)
        );
        let not_whole_table = valid_superblock(TwoGroupBlocks, SampleInodesPerGroup + 1);
        assert_eq!(
            classify_header(&not_whole_table, expected, &SampleUuid),
            (Ext2HeaderState::Invalid, None)
        );
    }

    fn descriptor_with(block_map: u32, inode_map: u32, table: u32, free_blocks: u16) -> [u8; 32] {
        let mut bytes = [0u8; ClassicProfile::DescriptorBytes];
        set_field(
            &mut bytes,
            GroupDescriptor::BlockBitmap,
            Ext2BlockNumber::new(block_map),
        );
        set_field(
            &mut bytes,
            GroupDescriptor::InodeBitmap,
            Ext2BlockNumber::new(inode_map),
        );
        set_field(
            &mut bytes,
            GroupDescriptor::InodeTable,
            Ext2BlockNumber::new(table),
        );
        set_field(&mut bytes, GroupDescriptor::FreeBlocksCount, free_blocks);
        set_field(&mut bytes, GroupDescriptor::FreeInodesCount, 32);
        set_field(&mut bytes, GroupDescriptor::UsedDirectoriesCount, 0);
        bytes
    }

    #[test]
    fn group_descriptor_valid_accepts_local_metadata() {
        let geometry = geometry_of(PartialThreeGroupBlocks);
        let good = descriptor_with(10, 11, 12, 100);
        assert!(group_descriptor_valid(
            geometry,
            group(0),
            SampleInodesPerGroup,
            &good
        ));
    }

    #[test]
    fn group_descriptor_valid_refuses_bad_metadata() {
        let geometry = geometry_of(PartialThreeGroupBlocks);
        let valid = |descriptor: &[u8], ipg: u32, number: u32| {
            group_descriptor_valid(geometry, group(number), ipg, descriptor)
        };
        assert!(
            !valid(&descriptor_with(10, 10, 12, 100), SampleInodesPerGroup, 0),
            "bitmaps equal"
        );
        assert!(
            !valid(&descriptor_with(0, 11, 12, 100), SampleInodesPerGroup, 0),
            "bitmap before group"
        );
        assert!(
            !valid(&descriptor_with(10, 11, 10, 100), SampleInodesPerGroup, 0),
            "table holds a bitmap"
        );
        assert!(
            !valid(&descriptor_with(10, 11, 12, 65535), SampleInodesPerGroup, 0),
            "free count too large"
        );
        assert!(
            !valid(
                &descriptor_with(10, 11, 12, 100)[..31],
                SampleInodesPerGroup,
                0
            ),
            "short descriptor"
        );
        assert!(!valid(&descriptor_with(10, 11, 12, 100), 0, 0), "no inodes");
        assert!(
            !valid(&descriptor_with(10, 11, 12, 100), 31, 0),
            "partial table block"
        );
        assert!(
            !valid(&descriptor_with(10, 11, 12, 100), SampleInodesPerGroup, 3),
            "group out of range"
        );
    }
}
