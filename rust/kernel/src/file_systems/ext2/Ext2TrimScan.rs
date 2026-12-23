//! The scan of a clean classic ext2 partition for free runs to discard, as a sans-IO state machine.
//! The caller owns the disk: each call of `advance` says which bytes to read next, or which run to
//! emit, and is given the bytes it asked for. Rust never performs I/O and never calls back, so the
//! caller drives the loop. Rust twin of Ext2TrimScanClean in src/kernel/src/ext2_trim_plan.h
//! (task #48). Concept: docs/os-concepts/ata-trim.md.
//!
//! The walk reads the superblock, then twice (a validation pass, then an emitting pass) every
//! group's descriptor and its block bitmap. Both passes read the same bytes in the same order, so
//! the caller's read trace is the same as the C++ original's.
#![forbid(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::{
    Ext2Geometry, Ext2HeaderState, classify_header, group_descriptor_valid,
};
use brook_shared::file_systems::ext2::Ext2OnDiskLayout::{
    ClassicProfile, Ext2Format, GroupDescriptor, StructureView, Superblock,
};
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2GroupCount::Ext2GroupCount;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;

use super::Ext2TrimGroup::{BitmapBytes, Ext2TrimGroup, validate_group};
use crate::storage::trim::TrimFreeRuns::{FreeRunCursor, FreeRunStep, next_free_run};
use crate::storage::trim::TrimRange::{TrimRange, WholeDevice};

/// The descriptor table starts in block 1: block 0 holds the superblock at byte 1024.
const DescriptorTableBlock: u64 = 1;
/// Blocks per group, as the arithmetic type the scan needs.
const GroupBlocks: u64 = ClassicProfile::BlocksPerGroup as u64;
const DescriptorBytes: u32 = ClassicProfile::DescriptorBytes as u32;
const SuperblockReadBytes: u32 = Ext2Format::SuperblockBytes as u32;
const BitmapReadBytes: u32 = BitmapBytes as u32;

/// Where the walk stands between calls, decoded from the cursor's integer field.
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ext2TrimPhase {
    Start = 0,
    AwaitingSuperblock = 1,
    AwaitingDescriptor = 2,
    AwaitingBitmap = 3,
    AwaitingEmitAck = 4,
    Finished = 5,
}

impl TryFrom<u32> for Ext2TrimPhase {
    type Error = ();

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        match value {
            phase if phase == Self::Start as u32 => Ok(Self::Start),
            phase if phase == Self::AwaitingSuperblock as u32 => Ok(Self::AwaitingSuperblock),
            phase if phase == Self::AwaitingDescriptor as u32 => Ok(Self::AwaitingDescriptor),
            phase if phase == Self::AwaitingBitmap as u32 => Ok(Self::AwaitingBitmap),
            phase if phase == Self::AwaitingEmitAck as u32 => Ok(Self::AwaitingEmitAck),
            phase if phase == Self::Finished as u32 => Ok(Self::Finished),
            _ => Err(()),
        }
    }
}

/// How the scan ended. `Cancelled` and `IoError` are decided by the caller, which owns the emit and
/// the read; they are here so one enum carries the whole outcome across the boundary.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ext2TrimScanResult {
    Ok = 0,
    IoError = 1,
    Invalid = 2,
    Dirty = 3,
    Cancelled = 4,
}

/// What the caller does next.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ext2TrimAction {
    Read = 0,
    Emit = 1,
    Finish = 2,
}

/// Which of the caller's buffers a read fills.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ext2TrimTarget {
    Superblock = 0,
    Descriptor = 1,
    Bitmap = 2,
}

/// The walk's state, carried by value from call to call. The phase and pass flag are integers
/// because the caller returns this cursor to Rust; `advance` validates them before using it.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2TrimScanCursor {
    pub phase: u32,
    pub partition: TrimRange,
    pub minimum_blocks: u32,
    pub blocks: Ext2BlockCount,
    pub groups: Ext2GroupCount,
    pub descriptor_bytes: ByteCount,
    pub descriptor_blocks: Ext2BlockCount,
    pub inodes_per_group: u32,
    pub expected_free: u32,
    pub second_pass: u8,
    pub group: Ext2GroupNumber,
    pub free_blocks: u64,
    pub plan: Ext2TrimGroup,
    pub run: FreeRunCursor,
}

// Value-state facades keep the by-value cursor within the reviewed stack-size bound.
const MaximumCursorBytes: usize = 256;
const _: () = assert!(size_of::<Ext2TrimScanCursor>() <= MaximumCursorBytes);

/// The caller's next step, with the cursor to pass back in.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2TrimAdvance {
    pub cursor: Ext2TrimScanCursor,
    pub action: Ext2TrimAction,
    pub target: Ext2TrimTarget,
    pub offset: ByteCount,
    pub length: u32,
    pub emit: TrimRange,
    pub result: Ext2TrimScanResult,
}

const _: () = assert!(size_of::<Ext2TrimAdvance>() <= MaximumCursorBytes);

impl Ext2TrimScanCursor {
    fn geometry(&self) -> Ext2Geometry {
        Ext2Geometry {
            blocks: self.blocks,
            groups: self.groups,
            descriptor_bytes: self.descriptor_bytes,
            descriptor_blocks: self.descriptor_blocks,
        }
    }

    fn set_geometry(&mut self, geometry: Ext2Geometry) {
        self.blocks = geometry.blocks;
        self.groups = geometry.groups;
        self.descriptor_bytes = geometry.descriptor_bytes;
        self.descriptor_blocks = geometry.descriptor_blocks;
    }
}

/// The start of a scan of `partition`, with at least `minimum_blocks` in each run.
pub fn begin(partition: TrimRange, minimum_blocks: u32) -> Ext2TrimScanCursor {
    Ext2TrimScanCursor {
        phase: Ext2TrimPhase::Start as u32,
        partition,
        minimum_blocks,
        blocks: Ext2BlockCount::new(0),
        groups: Ext2GroupCount::new(0),
        descriptor_bytes: ByteCount::new(0),
        descriptor_blocks: Ext2BlockCount::new(0),
        inodes_per_group: 0,
        expected_free: 0,
        second_pass: 0,
        group: Ext2GroupNumber::new(0),
        free_blocks: 0,
        plan: Ext2TrimGroup::empty(),
        run: FreeRunCursor::default(),
    }
}

fn finish(mut cursor: Ext2TrimScanCursor, result: Ext2TrimScanResult) -> Ext2TrimAdvance {
    cursor.phase = Ext2TrimPhase::Finished as u32;
    Ext2TrimAdvance {
        cursor,
        action: Ext2TrimAction::Finish,
        target: Ext2TrimTarget::Superblock,
        offset: ByteCount::new(0),
        length: 0,
        emit: TrimRange::new(0, 0),
        result,
    }
}

fn read(
    cursor: Ext2TrimScanCursor,
    target: Ext2TrimTarget,
    offset: ByteCount,
    length: u32,
) -> Ext2TrimAdvance {
    Ext2TrimAdvance {
        cursor,
        action: Ext2TrimAction::Read,
        target,
        offset,
        length,
        emit: TrimRange::new(0, 0),
        result: Ext2TrimScanResult::Ok,
    }
}

fn emit(cursor: Ext2TrimScanCursor, range: TrimRange) -> Ext2TrimAdvance {
    Ext2TrimAdvance {
        cursor,
        action: Ext2TrimAction::Emit,
        target: Ext2TrimTarget::Superblock,
        offset: ByteCount::new(0),
        length: 0,
        emit: range,
        result: Ext2TrimScanResult::Ok,
    }
}

/// Starts reading the descriptor of the cursor's group, or moves to the next pass or the end.
fn begin_group(mut cursor: Ext2TrimScanCursor) -> Ext2TrimAdvance {
    if u64::from(cursor.group.get()) >= u64::from(cursor.groups.get()) {
        if cursor.free_blocks != u64::from(cursor.expected_free) {
            return finish(cursor, Ext2TrimScanResult::Invalid);
        }
        if cursor.second_pass == 1 {
            return finish(cursor, Ext2TrimScanResult::Ok);
        }
        cursor.second_pass = 1;
        cursor.group = Ext2GroupNumber::new(0);
        cursor.free_blocks = 0;
        return begin_group(cursor);
    }
    let Some(descriptor_table) = ClassicProfile::BlockSize
        .get()
        .checked_mul(DescriptorTableBlock)
        .and_then(|table| {
            table
                .checked_add(u64::from(cursor.group.get()).checked_mul(u64::from(DescriptorBytes))?)
        })
    else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    cursor.phase = Ext2TrimPhase::AwaitingDescriptor as u32;
    read(
        cursor,
        Ext2TrimTarget::Descriptor,
        ByteCount::new(descriptor_table),
        DescriptorBytes,
    )
}

fn on_superblock(
    mut cursor: Ext2TrimScanCursor,
    superblock: &[u8],
    uuid: &[u8],
) -> Ext2TrimAdvance {
    let Some(expected_bytes) = cursor.partition.sectors.to_byte_count() else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    let (state, geometry) = classify_header(superblock, expected_bytes, uuid);
    match state {
        Ext2HeaderState::Invalid => return finish(cursor, Ext2TrimScanResult::Invalid),
        Ext2HeaderState::NeedsCheck => return finish(cursor, Ext2TrimScanResult::Dirty),
        Ext2HeaderState::Clean => {}
    }
    let (Some(geometry), Some(view)) = (geometry, StructureView::<Superblock>::new(superblock))
    else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    cursor.set_geometry(geometry);
    cursor.inodes_per_group = view.get(Superblock::InodesPerGroup);
    cursor.expected_free = view.get(Superblock::FreeBlocksCount);
    begin_group(cursor)
}

fn on_descriptor(mut cursor: Ext2TrimScanCursor, descriptor: &[u8]) -> Ext2TrimAdvance {
    let group = cursor.group;
    if !group_descriptor_valid(
        cursor.geometry(),
        group,
        cursor.inodes_per_group,
        descriptor,
    ) {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    }
    let Some(view) = StructureView::<GroupDescriptor>::new(descriptor) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    let block_bitmap = u64::from(view.get(GroupDescriptor::BlockBitmap).get());
    let Some(offset) = block_bitmap.checked_mul(ClassicProfile::BlockSize.get()) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    cursor.phase = Ext2TrimPhase::AwaitingBitmap as u32;
    read(
        cursor,
        Ext2TrimTarget::Bitmap,
        ByteCount::new(offset),
        BitmapReadBytes,
    )
}

fn on_bitmap(mut cursor: Ext2TrimScanCursor, descriptor: &[u8], bitmap: &[u8]) -> Ext2TrimAdvance {
    let group = cursor.group;
    let Some(plan) = validate_group(
        cursor.geometry(),
        cursor.partition,
        group,
        cursor.inodes_per_group,
        descriptor,
        bitmap,
        bitmap,
    ) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    let Some(free_total) = cursor.free_blocks.checked_add(u64::from(plan.free_blocks)) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    cursor.free_blocks = free_total;
    cursor.plan = plan;
    if cursor.second_pass == 0 {
        return next_group(cursor);
    }
    cursor.run = FreeRunCursor::default();
    emit_next(cursor, bitmap)
}

fn next_group(mut cursor: Ext2TrimScanCursor) -> Ext2TrimAdvance {
    match cursor.group.next() {
        Some(group) => {
            cursor.group = group;
            begin_group(cursor)
        }
        None => finish(cursor, Ext2TrimScanResult::Invalid),
    }
}

/// Walks the emitting pass of the current group: the next run, checked against the group's
/// reserved ranges, or the end of the group.
fn emit_next(cursor: Ext2TrimScanCursor, bitmap: &[u8]) -> Ext2TrimAdvance {
    let Some(group_begin) = u64::from(cursor.group.get()).checked_mul(GroupBlocks) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    let Some(remaining) = u64::from(cursor.blocks.get()).checked_sub(group_begin) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    let blocks = remaining.min(GroupBlocks) as u32;
    let step = next_free_run(bitmap, bitmap, blocks, cursor.minimum_blocks, cursor.run);
    match step {
        None => finish(cursor, Ext2TrimScanResult::Invalid),
        Some(FreeRunStep::Finished) => next_group(cursor),
        Some(FreeRunStep::Run { start, count, next }) => {
            let range = group_range(&cursor, group_begin, start, count);
            let Some(range) = range else {
                return finish(cursor, Ext2TrimScanResult::Invalid);
            };
            if !range.allowed(cursor.partition, cursor.plan.reserved_ranges()) {
                return finish(cursor, Ext2TrimScanResult::Invalid);
            }
            let mut cursor = cursor;
            cursor.run = next;
            cursor.phase = Ext2TrimPhase::AwaitingEmitAck as u32;
            emit(cursor, range)
        }
    }
}

/// The partition-absolute sectors of blocks `start..start+count` of the current group.
fn group_range(
    cursor: &Ext2TrimScanCursor,
    group_begin: u64,
    start: u32,
    count: u32,
) -> Option<TrimRange> {
    let first_block = group_begin.checked_add(u64::from(start))?;
    let sectors_per_block = ClassicProfile::SectorsPerBlock.get();
    let lba = cursor
        .partition
        .lba
        .get()
        .checked_add(first_block.checked_mul(sectors_per_block)?)?;
    let sectors = u64::from(count).checked_mul(sectors_per_block)?;
    Some(TrimRange::new(lba, sectors))
}

/// The next step of the scan. `superblock`, `descriptor` and `bitmap` are the caller's buffers at
/// their full sizes (1024, 32 and 4096 bytes), holding the bytes of the last read asked for, or the
/// earlier ones still in place. `uuid` is the identity the superblock must carry (16 bytes).
pub fn advance(
    mut cursor: Ext2TrimScanCursor,
    superblock: &[u8],
    descriptor: &[u8],
    bitmap: &[u8],
    uuid: &[u8],
) -> Ext2TrimAdvance {
    let Ok(phase) = Ext2TrimPhase::try_from(cursor.phase) else {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    };
    if cursor.second_pass > 1 {
        return finish(cursor, Ext2TrimScanResult::Invalid);
    }
    match phase {
        Ext2TrimPhase::Start => {
            if cursor.minimum_blocks == 0 || !cursor.partition.inside(WholeDevice) {
                return finish(cursor, Ext2TrimScanResult::Invalid);
            }
            cursor.phase = Ext2TrimPhase::AwaitingSuperblock as u32;
            read(
                cursor,
                Ext2TrimTarget::Superblock,
                Ext2Format::SuperblockDiskOffset,
                SuperblockReadBytes,
            )
        }
        Ext2TrimPhase::AwaitingSuperblock => on_superblock(cursor, superblock, uuid),
        Ext2TrimPhase::AwaitingDescriptor => on_descriptor(cursor, descriptor),
        Ext2TrimPhase::AwaitingBitmap => on_bitmap(cursor, descriptor, bitmap),
        Ext2TrimPhase::AwaitingEmitAck => emit_next(cursor, bitmap),
        Ext2TrimPhase::Finished => finish(cursor, Ext2TrimScanResult::Invalid),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use brook_shared::file_systems::ext2::Ext2OnDiskLayout::StructureViewMut;
    use brook_shared::units::Ext2BlockNumber::Ext2BlockNumber;

    /// The whole test partition: one admitted group of 32768 blocks, starting at sector 2048.
    const TestPartition: TrimRange = TrimRange::new(2048, 32_768 * 8);
    const TestUuid: [u8; 16] = [1; 16];
    const BlockBytes: usize = ClassicProfile::BlockBytes;
    const DiskBlocks: usize = 8;
    /// Blocks allocated by the structures alone: the backup superblock and descriptor table
    /// (0 and 1), both bitmaps (2 and 3) and the one-block inode table (4).
    const StructureBlocks: u32 = 5;
    const DescriptorBlock: usize = 1;
    const BitmapBlock: usize = 2;
    const SuperblockAt: usize = 1024;
    const MaximumSteps: usize = 100_000;
    const BitsPerByte: u32 = 8;
    const Clean: u16 = 1;
    const NeedsCheck: u16 = 2;

    fn set_bit(bitmap: &mut [u8], block: u32, on: bool) {
        let byte = (block / BitsPerByte) as usize;
        let mask = 1u8 << (block % BitsPerByte);
        if on {
            bitmap[byte] |= mask;
        } else {
            bitmap[byte] &= !mask;
        }
    }

    /// A one-group image. Allocated blocks are the structure blocks plus `extra_used`; the free
    /// counts are the true count plus `free_delta`; `clear_bit` clears one bitmap bit.
    fn image(extra_used: &[u32], state: u16, free_delta: i64, clear_bit: Option<u32>) -> Vec<u8> {
        let mut bytes = vec![0u8; DiskBlocks * BlockBytes];
        let allocated = StructureBlocks + extra_used.len() as u32;
        let free = (i64::from(ClassicProfile::BlocksPerGroup - allocated) + free_delta) as u32;
        let mut bitmap = [0u8; BlockBytes];
        for block in 0..StructureBlocks {
            set_bit(&mut bitmap, block, true);
        }
        for &block in extra_used {
            set_bit(&mut bitmap, block, true);
        }
        if let Some(block) = clear_bit {
            set_bit(&mut bitmap, block, false);
        }
        bytes[BitmapBlock * BlockBytes..(BitmapBlock + 1) * BlockBytes].copy_from_slice(&bitmap);

        let mut descriptor = [0u8; 32];
        if let Some(mut view) = StructureViewMut::<GroupDescriptor>::new(&mut descriptor) {
            view.put(GroupDescriptor::BlockBitmap, Ext2BlockNumber::new(2));
            view.put(GroupDescriptor::InodeBitmap, Ext2BlockNumber::new(3));
            view.put(GroupDescriptor::InodeTable, Ext2BlockNumber::new(4));
            view.put(GroupDescriptor::FreeBlocksCount, free as u16);
            view.put(GroupDescriptor::FreeInodesCount, 21);
        }
        bytes[DescriptorBlock * BlockBytes..DescriptorBlock * BlockBytes + 32]
            .copy_from_slice(&descriptor);

        let mut superblock = [0u8; 1024];
        if let Some(mut view) = StructureViewMut::<Superblock>::new(&mut superblock) {
            view.put(Superblock::Magic, Ext2Format::Magic);
            view.put(Superblock::State, state);
            view.put(Superblock::Errors, Ext2Format::ErrorsContinue);
            view.put(Superblock::CreatorOs, Ext2Format::CreatorOsLinux);
            view.put(Superblock::RevisionLevel, Ext2Format::RevisionDynamic);
            view.put(Superblock::FirstInode, Ext2Format::FirstNonReservedInode);
            view.put(Superblock::InodeSize, ClassicProfile::InodeBytes as u16);
            view.put(Superblock::LogBlockSize, ClassicProfile::LogBlockSize);
            view.put(Superblock::LogFragmentSize, ClassicProfile::LogFragmentSize);
            view.put(Superblock::BlocksPerGroup, ClassicProfile::BlocksPerGroup);
            view.put(
                Superblock::FragmentsPerGroup,
                ClassicProfile::BlocksPerGroup,
            );
            view.put(Superblock::InodesPerGroup, 32);
            view.put(Superblock::InodesCount, 32);
            view.put(Superblock::BlocksCount, ClassicProfile::BlocksPerGroup);
            view.put(Superblock::FreeBlocksCount, free);
            view.put(Superblock::FreeInodesCount, 21);
            view.put(
                Superblock::MaximumMountCount,
                Ext2Format::MaximumMountCountNever,
            );
            let features = ClassicProfile::AdmittedFeatures;
            view.put(Superblock::FeatureCompatible, features.compatible);
            view.put(Superblock::FeatureIncompatible, features.incompatible);
            view.put(
                Superblock::FeatureReadOnlyCompatible,
                features.read_only_compatible,
            );
            view.put(Superblock::Uuid, TestUuid);
        }
        bytes[SuperblockAt..SuperblockAt + 1024].copy_from_slice(&superblock);
        bytes
    }

    /// Runs the scan the way the facade does, against `disk`: returns the verdict and each run.
    fn scan(disk: &[u8], minimum: u32) -> (Ext2TrimScanResult, Vec<TrimRange>) {
        let mut cursor = begin(TestPartition, minimum);
        let mut superblock = [0u8; 1024];
        let mut descriptor = [0u8; 32];
        let mut bitmap = [0u8; BlockBytes];
        let mut emitted = Vec::new();
        for _ in 0..MaximumSteps {
            let step = advance(cursor, &superblock, &descriptor, &bitmap, &TestUuid);
            cursor = step.cursor;
            match step.action {
                Ext2TrimAction::Read => {
                    let start = step.offset.get() as usize;
                    let Some(source) = disk.get(start..start + step.length as usize) else {
                        return (Ext2TrimScanResult::IoError, emitted);
                    };
                    match step.target {
                        Ext2TrimTarget::Superblock => superblock.copy_from_slice(source),
                        Ext2TrimTarget::Descriptor => descriptor.copy_from_slice(source),
                        Ext2TrimTarget::Bitmap => bitmap.copy_from_slice(source),
                    }
                }
                Ext2TrimAction::Emit => emitted.push(step.emit),
                Ext2TrimAction::Finish => return (step.result, emitted),
            }
        }
        (Ext2TrimScanResult::IoError, emitted)
    }

    /// The run of free blocks from `first` to the end of the group, in partition sectors.
    fn run_to_end(first: u32) -> TrimRange {
        TrimRange::new(
            2048 + u64::from(first) * 8,
            u64::from(ClassicProfile::BlocksPerGroup - first) * 8,
        )
    }

    #[test]
    fn a_clean_group_emits_its_free_run_after_the_structures() {
        let (result, runs) = scan(&image(&[], Clean, 0, None), 1);
        assert_eq!(result, Ext2TrimScanResult::Ok);
        assert_eq!(runs, vec![run_to_end(StructureBlocks)]);
    }

    #[test]
    fn an_allocated_block_splits_the_free_space_into_two_runs() {
        let (result, runs) = scan(&image(&[1000], Clean, 0, None), 1);
        assert_eq!(result, Ext2TrimScanResult::Ok);
        assert_eq!(
            runs,
            vec![
                TrimRange::new(2048 + 5 * 8, (1000 - 5) * 8),
                run_to_end(1001),
            ]
        );
    }

    #[test]
    fn runs_shorter_than_the_minimum_are_not_emitted() {
        let (result, runs) = scan(&image(&[1000], Clean, 0, None), 32_000);
        assert_eq!(result, Ext2TrimScanResult::Ok);
        assert!(runs.is_empty());
    }

    #[test]
    fn a_dirty_superblock_is_refused() {
        let (result, runs) = scan(&image(&[], NeedsCheck, 0, None), 1);
        assert_eq!(result, Ext2TrimScanResult::Dirty);
        assert!(runs.is_empty());
    }

    #[test]
    fn a_free_count_that_disagrees_with_the_bitmap_is_invalid() {
        let (result, runs) = scan(&image(&[], Clean, 1, None), 1);
        assert_eq!(result, Ext2TrimScanResult::Invalid);
        assert!(runs.is_empty());
    }

    #[test]
    fn a_cleared_metadata_bit_is_never_trimmed() {
        let (result, runs) = scan(&image(&[], Clean, 0, Some(BitmapBlock as u32)), 1);
        assert_eq!(result, Ext2TrimScanResult::Invalid);
        assert!(runs.is_empty());
    }

    #[test]
    fn a_zero_minimum_is_refused_before_any_read() {
        let step = advance(begin(TestPartition, 0), &[], &[], &[], &[]);
        assert_eq!(step.action, Ext2TrimAction::Finish);
        assert_eq!(step.result, Ext2TrimScanResult::Invalid);
    }

    #[test]
    fn a_partition_outside_the_device_is_refused_before_any_read() {
        let step = advance(begin(TrimRange::new(u64::MAX, 1), 1), &[], &[], &[], &[]);
        assert_eq!(step.result, Ext2TrimScanResult::Invalid);
    }

    #[test]
    fn the_first_request_is_the_superblock_at_byte_1024() {
        let step = advance(begin(TestPartition, 1), &[], &[], &[], &[]);
        assert_eq!(step.action, Ext2TrimAction::Read);
        assert_eq!(step.target, Ext2TrimTarget::Superblock);
        assert_eq!(step.offset, ByteCount::new(1024));
        assert_eq!(step.length, SuperblockReadBytes);
        assert_eq!(step.cursor.phase, Ext2TrimPhase::AwaitingSuperblock as u32);
    }

    #[test]
    fn phase_values_decode_to_their_named_states() {
        for (raw, phase) in [
            (0, Ext2TrimPhase::Start),
            (1, Ext2TrimPhase::AwaitingSuperblock),
            (2, Ext2TrimPhase::AwaitingDescriptor),
            (3, Ext2TrimPhase::AwaitingBitmap),
            (4, Ext2TrimPhase::AwaitingEmitAck),
            (5, Ext2TrimPhase::Finished),
        ] {
            assert_eq!(Ext2TrimPhase::try_from(raw), Ok(phase));
        }
    }

    #[test]
    fn an_unknown_phase_finishes_without_a_request() {
        for raw in [6, 255, u32::MAX] {
            let mut cursor = begin(TestPartition, 1);
            cursor.phase = raw;
            assert_eq!(Ext2TrimPhase::try_from(raw), Err(()));
            let step = advance(cursor, &[], &[], &[], &[]);
            assert_eq!(
                (step.action, step.result),
                (Ext2TrimAction::Finish, Ext2TrimScanResult::Invalid)
            );
            assert_eq!(step.cursor.phase, Ext2TrimPhase::Finished as u32);
        }
    }

    #[test]
    fn pass_flags_accept_only_zero_and_one() {
        for pass in [0, 1] {
            let mut cursor = begin(TestPartition, 1);
            cursor.second_pass = pass;
            let step = advance(cursor, &[], &[], &[], &[]);
            assert_eq!(step.action, Ext2TrimAction::Read);
            assert_eq!(step.cursor.second_pass, pass);
        }
        for pass in [2, u8::MAX] {
            let mut cursor = begin(TestPartition, 1);
            cursor.second_pass = pass;
            let step = advance(cursor, &[], &[], &[], &[]);
            assert_eq!(
                (step.action, step.result),
                (Ext2TrimAction::Finish, Ext2TrimScanResult::Invalid)
            );
            assert_eq!(step.cursor.phase, Ext2TrimPhase::Finished as u32);
        }
    }

    #[test]
    fn a_zeroed_superblock_is_invalid() {
        let first = advance(begin(TestPartition, 1), &[], &[], &[], &[]);
        let step = advance(first.cursor, &[0u8; 1024], &[], &[], &TestUuid);
        assert_eq!(step.result, Ext2TrimScanResult::Invalid);
        assert_eq!(step.action, Ext2TrimAction::Finish);
    }

    /// The emitting pass checks each run against the group's reserved ranges, whatever the bitmap
    /// says (moved from test_ext2_trim_split, TestEmitGroupRuns).
    #[test]
    fn a_free_run_over_a_reserved_range_is_never_emitted() {
        let mut cursor = begin(TestPartition, 4);
        cursor.phase = Ext2TrimPhase::AwaitingEmitAck as u32;
        cursor.second_pass = 1;
        cursor.blocks = Ext2BlockCount::new(ClassicProfile::BlocksPerGroup);
        cursor.groups = Ext2GroupCount::new(1);
        cursor.plan.reserved[0] = TrimRange::new(2048, 2 * 8);
        cursor.plan.reserved_count = 1;
        let mut bitmap = [0u8; BlockBytes];
        let refused = advance(cursor, &[], &[], &bitmap, &TestUuid);
        assert_eq!(refused.action, Ext2TrimAction::Finish);
        assert_eq!(refused.result, Ext2TrimScanResult::Invalid);
        set_bit(&mut bitmap, 0, true);
        set_bit(&mut bitmap, 1, true);
        let step = advance(cursor, &[], &[], &bitmap, &TestUuid);
        assert_eq!(step.action, Ext2TrimAction::Emit);
        assert_eq!(step.emit, run_to_end(2));
    }
}
