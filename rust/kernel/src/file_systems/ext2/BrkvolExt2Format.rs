//! Formats a fresh BRKVOL data area as ext2, as a sans-IO step machine. Rust decides the next block
//! write and fills the caller's scratch with exactly its bytes; the C++ facade performs the write and
//! asks again. Rust never writes to a device and never calls back. Rust twin of BrkvolExt2Format in
//! src/kernel/src/brkvol_ext2_format.h (task #45), with the write order kept exactly. Why: an
//! encrypted volume writes each block through the cipher, so no Rust frame may be live during I/O
//! (docs/os-concepts/ext2-on-disk-layout.md, Fable's #123 ruling).
//!
//! Each call validates its layout and cursor. The descriptor table is rebuilt at Start and before
//! every descriptor write, so no step depends on scratch data retained by an earlier call.
#![forbid(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::has_backup;
use brook_shared::file_systems::ext2::Ext2OnDiskLayout::{
    ClassicProfile, DirectoryEntryPlan, Ext2Block, Ext2Format, GroupDescriptor, IdentifierBytes,
    Inode, StructureViewMut, Superblock, SuperblockPosition,
};
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2BlockNumber::Ext2BlockNumber;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;

use super::BrkvolExt2Plan::{
    BackupSuperblockBlocks, BlockBytes, BlocksPerGroup, BrkvolExt2Layout, DirectoryCount,
    MaximumTotalInodes, ReservedInodes,
};

/// Result code for a layout the format refuses, as the C++ returns it: -EINVAL.
pub const InvalidLayout: i32 = -22;
/// Result code for a write the caller reports as failed, as the C++ returns it: -EIO.
pub const WriteFailed: i32 = -5;
/// Blocks at the start of the scratch that the working area uses for the group writes.
pub const ScratchWorkingBlocks: u64 = 16;
/// Bits in one bitmap byte.
pub const BitsPerByte: u32 = 8;
/// Volume label written into every superblock.
pub const VolumeLabel: &[u8] = b"brkvol";
/// The short directory-entry record length: a 4-byte-aligned header plus a one-character name.
pub const ShortDirentBytes: u16 = 12;
/// Group-0 root directory mode: a directory with 0755 permissions.
pub const RootDirectoryMode: u16 = Ext2Format::ModeDirectory | 0o755;
/// Group-0 lost+found mode: a directory with 0700 permissions.
pub const LostFoundDirectoryMode: u16 = Ext2Format::ModeDirectory | 0o700;
/// Links to the root directory: itself, ".", and lost+found's "..".
pub const RootDirectoryLinks: u16 = 3;
/// Links to lost+found: itself and ".".
pub const LostFoundDirectoryLinks: u16 = 2;
/// Byte offset of the lost+found entry in the root directory block: after "." and "..".
pub const LostFoundEntryOffset: usize = 2 * (ShortDirentBytes as usize);
/// Bytes of a block-group descriptor table entry.
pub const DescriptorBytes: u64 = ClassicProfile::DescriptorBytes as u64;
/// Bits in one block bitmap (one block).
pub const BlockBitmapBits: u32 = (BlockBytes as u32) * BitsPerByte;
/// Bits held by an inode bitmap block, which bounds the inodes of a group.
pub const InodeBitmapBits: u32 = BlockBitmapBits;
/// The descriptor table starts one block after the group's first block, which is its superblock backup.
const FirstDescriptorBlockOffset: u64 = 1;
/// Every stage but the inode table writes a single block at a time.
const SingleBlockWrite: u32 = 1;

/// The cursor between calls: which stage the next write belongs to, the group, and a stage index
/// (descriptor block, or the first block of the next inode-table chunk). All zero is the start.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub struct BrkvolExt2FormatCursor {
    pub stage: u32,
    pub group: u32,
    pub index: u32,
}

/// What the caller does next: write, or stop with `result`.
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BrkvolExt2FormatAction {
    Write = 0,
    Finished = 1,
}

/// One step. On Write, the caller writes `count` blocks at `block` from the scratch at
/// `data_offset_bytes`, then calls again with `cursor`. On Finished, `result` is the answer.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BrkvolExt2FormatStep {
    pub cursor: BrkvolExt2FormatCursor,
    pub action: BrkvolExt2FormatAction,
    /// Filesystem block (4096 bytes) of the write, not a 512-byte device sector.
    pub block: Ext2BlockNumber,
    pub count: Ext2BlockCount,
    pub data_offset_bytes: ByteCount,
    pub result: i32,
}

/// The stages of the format, in the order the C++ template writes them.
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Stage {
    Start = 0,
    GroupSuperblock = 1,
    GroupDescriptor = 2,
    GroupBlockBitmap = 3,
    GroupInodeBitmap = 4,
    GroupInodeTable = 5,
    RootDirectory = 6,
    LostFoundDirectory = 7,
    Finished = 8,
}

impl Stage {
    /// Whether the stage writes something of the cursor's group, so the group must exist.
    /// GroupSuperblock is not one: it is where a cursor one past the last group moves on.
    fn belongs_to_a_group(self) -> bool {
        matches!(
            self,
            Stage::GroupDescriptor
                | Stage::GroupBlockBitmap
                | Stage::GroupInodeBitmap
                | Stage::GroupInodeTable
        )
    }
}

/// Every stage, in order, so a cursor's stage number can be decoded without a numeric match.
const AllStages: &[Stage] = &[
    Stage::Start,
    Stage::GroupSuperblock,
    Stage::GroupDescriptor,
    Stage::GroupBlockBitmap,
    Stage::GroupInodeBitmap,
    Stage::GroupInodeTable,
    Stage::RootDirectory,
    Stage::LostFoundDirectory,
    Stage::Finished,
];

impl TryFrom<u32> for Stage {
    type Error = ();

    fn try_from(value: u32) -> Result<Self, ()> {
        AllStages
            .iter()
            .copied()
            .find(|stage| *stage as u32 == value)
            .ok_or(())
    }
}

/// The blocks of one group, as the C++ `Group` computes them. Wrapping arithmetic keeps the C++
/// unsigned behaviour for any layout; `advance` refuses the layouts where that would matter.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct GroupPlan {
    first: u64,
    end: u64,
    block_bitmap: u64,
    inode_bitmap: u64,
    inode_table: u64,
    used: u64,
}

fn group_plan(layout: &BrkvolExt2Layout, group: u32) -> GroupPlan {
    let first = u64::from(group) * BlocksPerGroup;
    let blocks = u64::from(layout.blocks.get());
    let end = if first.wrapping_add(BlocksPerGroup) < blocks {
        first.wrapping_add(BlocksPerGroup)
    } else {
        blocks
    };
    let group_number = Ext2GroupNumber::new(group);
    let backup = if has_backup(group_number) {
        BackupSuperblockBlocks + u64::from(layout.descriptor_blocks.get())
    } else {
        0
    };
    let block_bitmap = first.wrapping_add(backup);
    let inode_bitmap = block_bitmap.wrapping_add(1);
    let inode_table = inode_bitmap.wrapping_add(1);
    let mut at = inode_table.wrapping_add(u64::from(layout.inode_table_blocks.get()));
    if group == 0 {
        at = at.wrapping_add(DirectoryCount);
    }
    GroupPlan {
        first,
        end,
        block_bitmap,
        inode_bitmap,
        inode_table,
        used: at.wrapping_sub(first),
    }
}

/// The free blocks of each group, summed. Recomputed where a superblock needs it.
fn free_blocks(layout: &BrkvolExt2Layout) -> u64 {
    let mut total = 0u64;
    for group in 0..layout.groups.get() {
        let plan = group_plan(layout, group);
        total = total.wrapping_add(group_free_blocks(&plan));
    }
    total
}

fn group_free_blocks(plan: &GroupPlan) -> u64 {
    plan.end.wrapping_sub(plan.first).wrapping_sub(plan.used)
}

/// The inodes a group has free: group 0 loses the reserved ones.
fn group_free_inodes(layout: &BrkvolExt2Layout, group: u32) -> u32 {
    if group == 0 {
        layout.inodes_per_group.wrapping_sub(ReservedInodes)
    } else {
        layout.inodes_per_group
    }
}

/// The layout checks the C++ `ValidateBrkvolLayout` makes, plus two more. Plan-produced layouts
/// always pass all of them.
/// - The descriptor table must fit its blocks. The C++ wrote past the table's blocks into the rest
///   of the caller's scratch, which is undefined behaviour once the write crosses the scratch's end.
/// - Each group's span (end minus first block, wrapping, with the end clamped to the volume) and its
///   metadata must each be at most one group. The span wraps only for a group that starts strictly
///   past the end of the volume; a group starting exactly at the end has span 0 and passes, as in the
///   C++. This one is a declared deviation (D1 in src/tests/rust_parity/brkvol_ext2_format/main.cpp),
///   not undefined behaviour: the C++ wrapped its free counts and wrote past the volume or set
///   bitmap bits beyond one block. Rust refuses such a layout before the first write.
fn validate(layout: &BrkvolExt2Layout, scratch_blocks: u32) -> bool {
    let descriptor_blocks = u64::from(layout.descriptor_blocks.get());
    if u64::from(scratch_blocks) < ScratchWorkingBlocks + descriptor_blocks {
        return false;
    }
    let Some(last_group) = layout.groups.get().checked_sub(1) else {
        return false;
    };
    if layout.blocks.get() == 0 || layout.inodes_per_group == 0 {
        return false;
    }
    let inodes = u64::from(layout.inodes_per_group) * u64::from(layout.groups.get());
    if inodes > MaximumTotalInodes || inodes < u64::from(ReservedInodes) {
        return false;
    }
    let descriptor_bytes = u64::from(layout.groups.get()) * DescriptorBytes;
    if descriptor_bytes > descriptor_blocks * BlockBytes {
        return false;
    }
    // Group zero has the largest metadata footprint: it has a backup and both directories.
    // Group starts increase monotonically, and every earlier end is clamped to one group.
    // Checking the last group's span therefore also checks every earlier span, including the
    // permitted zero-span group whose first block equals the volume end.
    let first = group_plan(layout, 0);
    let last = group_plan(layout, last_group);
    first.used <= BlocksPerGroup && last.end.wrapping_sub(last.first) <= BlocksPerGroup
}

/// Checks that the returned state is one the stage walk could accept for this layout.
fn cursor_valid(stage: Stage, cursor: BrkvolExt2FormatCursor, layout: &BrkvolExt2Layout) -> bool {
    if stage.belongs_to_a_group() && cursor.group >= layout.groups.get() {
        return false;
    }
    match stage {
        Stage::Start | Stage::RootDirectory | Stage::LostFoundDirectory | Stage::Finished => {
            cursor.group == 0 && cursor.index == 0
        }
        Stage::GroupSuperblock => cursor.group <= layout.groups.get() && cursor.index == 0,
        Stage::GroupDescriptor => {
            has_backup(Ext2GroupNumber::new(cursor.group))
                && cursor.index <= layout.descriptor_blocks.get()
        }
        Stage::GroupBlockBitmap | Stage::GroupInodeBitmap => cursor.index == 0,
        Stage::GroupInodeTable => {
            let blocks = layout.inode_table_blocks.get();
            cursor.index <= blocks
                && (cursor.index == blocks
                    || u64::from(cursor.index).is_multiple_of(ScratchWorkingBlocks))
        }
    }
}

/// The descriptor table: the scratch tail after the working area, one block per descriptor block.
fn descriptor_table<'a>(layout: &BrkvolExt2Layout, scratch: &'a mut [u8]) -> Option<&'a mut [u8]> {
    let start = usize::try_from(ScratchWorkingBlocks * BlockBytes).ok()?;
    let length = usize::try_from(u64::from(layout.descriptor_blocks.get()) * BlockBytes).ok()?;
    scratch.get_mut(start..start.checked_add(length)?)
}

/// The block at `index` of the scratch, as a fixed-size block. None if the scratch is too short.
fn block_at(scratch: &mut [u8], index: u64) -> Option<&mut Ext2Block> {
    let start = usize::try_from(index.checked_mul(BlockBytes)?).ok()?;
    let end = start.checked_add(ClassicProfile::BlockBytes)?;
    <&mut Ext2Block>::try_from(scratch.get_mut(start..end)?).ok()
}

/// The bytes of the scratch that hold blocks `[0, count)` of the working area.
fn working_bytes(scratch: &mut [u8], count: u64) -> Option<&mut [u8]> {
    let end = usize::try_from(count.checked_mul(BlockBytes)?).ok()?;
    scratch.get_mut(..end)
}

fn set_bit(map: &mut [u8], bit: u32) {
    let index = usize::try_from(bit / BitsPerByte).unwrap_or(usize::MAX);
    if let Some(byte) = map.get_mut(index) {
        *byte |= 1u8 << (bit % BitsPerByte);
    }
}

fn put_superblock(
    layout: &BrkvolExt2Layout,
    uuid: &[u8; IdentifierBytes],
    now: u32,
    group: u32,
    block: &mut Ext2Block,
) -> Option<()> {
    block.fill(0);
    let position = if group == 0 {
        SuperblockPosition::PrimaryAfterBootBlock
    } else {
        SuperblockPosition::BackupAtBlockStart
    };
    let inodes = u64::from(layout.inodes_per_group) * u64::from(layout.groups.get());
    let free = free_blocks(layout);
    let mut superblock = position.view_mut(block)?;
    superblock.put_low_bits_32(Superblock::InodesCount, inodes);
    superblock.put(Superblock::BlocksCount, layout.blocks.get());
    superblock.put_low_bits_32(Superblock::FreeBlocksCount, free);
    superblock.put_low_bits_32(
        Superblock::FreeInodesCount,
        inodes.wrapping_sub(u64::from(ReservedInodes)),
    );
    superblock.put(Superblock::LogBlockSize, ClassicProfile::LogBlockSize);
    superblock.put(Superblock::LogFragmentSize, ClassicProfile::LogFragmentSize);
    superblock.put(Superblock::BlocksPerGroup, ClassicProfile::BlocksPerGroup);
    superblock.put(
        Superblock::FragmentsPerGroup,
        ClassicProfile::BlocksPerGroup,
    );
    superblock.put(Superblock::InodesPerGroup, layout.inodes_per_group);
    superblock.put(Superblock::WriteTime, now);
    superblock.put(
        Superblock::MaximumMountCount,
        Ext2Format::MaximumMountCountNever,
    );
    superblock.put(Superblock::Magic, Ext2Format::Magic);
    superblock.put(Superblock::State, Ext2Format::StateClean);
    superblock.put(Superblock::Errors, Ext2Format::ErrorsContinue);
    superblock.put(Superblock::LastCheckTime, now);
    superblock.put(Superblock::RevisionLevel, Ext2Format::RevisionDynamic);
    superblock.put(Superblock::FirstInode, Ext2Format::FirstNonReservedInode);
    superblock.put(Superblock::InodeSize, ClassicProfile::InodeBytes as u16);
    superblock.put_low_bits_16(Superblock::BlockGroupNumber, group);
    superblock.put(
        Superblock::FeatureIncompatible,
        ClassicProfile::AdmittedFeatures.incompatible,
    );
    superblock.put(
        Superblock::FeatureReadOnlyCompatible,
        ClassicProfile::AdmittedFeatures.read_only_compatible,
    );
    superblock.put(Superblock::Uuid, *uuid);
    let mut label = [0u8; IdentifierBytes];
    label[..VolumeLabel.len()].copy_from_slice(VolumeLabel);
    superblock.put(Superblock::VolumeName, label);
    Some(())
}

/// Builds the descriptor table in the scratch tail: one 32-byte entry per group, zero elsewhere.
fn build_descriptor_table(layout: &BrkvolExt2Layout, table: &mut [u8]) -> Option<()> {
    table.fill(0);
    for group in 0..layout.groups.get() {
        let plan = group_plan(layout, group);
        let offset = usize::try_from(u64::from(group) * DescriptorBytes).ok()?;
        let mut descriptor = StructureViewMut::<GroupDescriptor>::within(table, offset)?;
        descriptor.put(
            GroupDescriptor::BlockBitmap,
            Ext2BlockNumber::new(plan.block_bitmap as u32),
        );
        descriptor.put(
            GroupDescriptor::InodeBitmap,
            Ext2BlockNumber::new(plan.inode_bitmap as u32),
        );
        descriptor.put(
            GroupDescriptor::InodeTable,
            Ext2BlockNumber::new(plan.inode_table as u32),
        );
        descriptor.put_low_bits_16(
            GroupDescriptor::FreeBlocksCount,
            group_free_blocks(&plan) as u32,
        );
        descriptor.put_low_bits_16(
            GroupDescriptor::FreeInodesCount,
            group_free_inodes(layout, group),
        );
        let directories = if group == 0 { DirectoryCount as u16 } else { 0 };
        descriptor.put(GroupDescriptor::UsedDirectoriesCount, directories);
    }
    Some(())
}

fn set_group_block_bitmap(plan: &GroupPlan, block: &mut Ext2Block) {
    block.fill(0);
    for bit in 0..plan.used {
        set_bit(block, bit as u32);
    }
    for bit in (plan.end.wrapping_sub(plan.first))..u64::from(BlockBitmapBits) {
        set_bit(block, bit as u32);
    }
}

fn set_group_inode_bitmap(layout: &BrkvolExt2Layout, group: u32, block: &mut Ext2Block) {
    block.fill(0);
    if group == 0 {
        for bit in 0..ReservedInodes {
            set_bit(block, bit);
        }
    }
    for bit in layout.inodes_per_group..InodeBitmapBits {
        set_bit(block, bit);
    }
}

/// Writes one directory inode into an inode-table block at byte `offset`.
fn initialize_directory_inode(
    table: &mut [u8],
    offset: usize,
    mode: u16,
    links: u16,
    now: u32,
    block: u32,
) -> Option<()> {
    let mut inode = StructureViewMut::<Inode>::within(table, offset)?;
    inode.put(Inode::Mode, mode);
    inode.put(Inode::Size, ClassicProfile::BlockBytes as u32);
    inode.put(Inode::AccessTime, now);
    inode.put(Inode::ChangeTime, now);
    inode.put(Inode::ModificationTime, now);
    inode.put(Inode::LinksCount, links);
    inode.put(
        Inode::SectorCount,
        ClassicProfile::SectorsPerBlock.get() as u32,
    );
    inode.put(Inode::FirstBlock, Ext2BlockNumber::new(block));
    Some(())
}

/// The inode-table offset of inode `number`, which is always inside the first table block.
const fn inode_offset(number: u32) -> usize {
    ((number - Ext2Format::FirstInodeNumber) as usize) * ClassicProfile::InodeBytes
}

/// The root and lost+found directory blocks: they follow group 0's inode table.
fn directory_blocks(layout: &BrkvolExt2Layout) -> (u64, u64) {
    let root = group_plan(layout, 0)
        .inode_table
        .wrapping_add(u64::from(layout.inode_table_blocks.get()));
    (root, root.wrapping_add(1))
}

/// The root directory block: ".", "..", and the lost+found entry, which runs to the end of the block.
fn put_root_directory(block: &mut Ext2Block) -> Option<()> {
    block.fill(0);
    let file_type = Ext2Format::DirectoryFileType;
    DirectoryEntryPlan::new(0, Ext2Format::RootInode, ShortDirentBytes, b".", file_type)?
        .write(block);
    DirectoryEntryPlan::new(
        usize::from(ShortDirentBytes),
        Ext2Format::RootInode,
        ShortDirentBytes,
        b"..",
        file_type,
    )?
    .write(block);
    DirectoryEntryPlan::new(
        LostFoundEntryOffset,
        ReservedInodes,
        u16::try_from(ClassicProfile::BlockBytes - LostFoundEntryOffset).ok()?,
        b"lost+found",
        file_type,
    )?
    .write(block);
    Some(())
}

/// The lost+found directory block: "." and "..", with ".." running to the end of the block.
fn put_lost_found_directory(block: &mut Ext2Block) -> Option<()> {
    block.fill(0);
    let file_type = Ext2Format::DirectoryFileType;
    DirectoryEntryPlan::new(0, ReservedInodes, ShortDirentBytes, b".", file_type)?.write(block);
    DirectoryEntryPlan::new(
        usize::from(ShortDirentBytes),
        Ext2Format::RootInode,
        u16::try_from(ClassicProfile::BlockBytes - usize::from(ShortDirentBytes)).ok()?,
        b"..",
        file_type,
    )?
    .write(block);
    Some(())
}

/// The next step for the cursor, filling the scratch for a write where one is due. The cursor is
/// by-value state the caller hands back (Fable's N1004 value-state convention), so it is not
/// trusted: a write that would not lie inside the scratch is refused, whatever cursor led to it.
/// The facade reads `count` blocks at `data_offset_bytes` of the scratch for each write.
pub fn advance(
    layout: &BrkvolExt2Layout,
    uuid: &[u8; IdentifierBytes],
    now: u32,
    scratch_blocks: u32,
    cursor: BrkvolExt2FormatCursor,
    scratch: &mut [u8],
) -> BrkvolExt2FormatStep {
    let step = next_step(layout, uuid, now, scratch_blocks, cursor, scratch);
    if step.action == BrkvolExt2FormatAction::Write && !write_fits(&step, scratch.len()) {
        return refused(cursor);
    }
    step
}

/// Whether the write `step` asks for, `count` blocks from `data_offset_bytes`, lies inside a
/// scratch of `scratch_bytes` bytes.
fn write_fits(step: &BrkvolExt2FormatStep, scratch_bytes: usize) -> bool {
    let Some(length) = u64::from(step.count.get()).checked_mul(BlockBytes) else {
        return false;
    };
    let Some(end) = step.data_offset_bytes.get().checked_add(length) else {
        return false;
    };
    u64::try_from(scratch_bytes).is_ok_and(|bytes| end <= bytes)
}

/// The step `advance` returns before its scratch-bounds check: the stage walk itself.
fn next_step(
    layout: &BrkvolExt2Layout,
    uuid: &[u8; IdentifierBytes],
    now: u32,
    scratch_blocks: u32,
    cursor: BrkvolExt2FormatCursor,
    scratch: &mut [u8],
) -> BrkvolExt2FormatStep {
    let Some(scratch_bytes) = u64::from(scratch_blocks).checked_mul(BlockBytes) else {
        return refused(cursor);
    };
    if u64::try_from(scratch.len()).ok() != Some(scratch_bytes) {
        return refused(cursor);
    }
    let Ok(stage) = Stage::try_from(cursor.stage) else {
        return refused(cursor);
    };
    if !validate(layout, scratch_blocks) || !cursor_valid(stage, cursor, layout) {
        return refused(cursor);
    }
    let rebuild_descriptors =
        |scratch: &mut [u8]| build_descriptor_table(layout, descriptor_table(layout, scratch)?);
    let mut at = cursor;
    loop {
        let Ok(stage) = Stage::try_from(at.stage) else {
            return refused(at);
        };
        if stage.belongs_to_a_group() && at.group >= layout.groups.get() {
            return refused(at);
        }
        match stage {
            Stage::Start => {
                if rebuild_descriptors(scratch).is_none() {
                    return refused(at);
                }
                at = BrkvolExt2FormatCursor {
                    stage: Stage::GroupSuperblock as u32,
                    group: 0,
                    index: 0,
                };
            }
            Stage::GroupSuperblock => {
                if at.group >= layout.groups.get() {
                    at = next_stage(Stage::RootDirectory, 0, 0);
                    continue;
                }
                if !has_backup(Ext2GroupNumber::new(at.group)) {
                    at = next_stage(Stage::GroupBlockBitmap, at.group, 0);
                    continue;
                }
                let plan = group_plan(layout, at.group);
                let Some(block) = block_at(scratch, 0) else {
                    return refused(at);
                };
                if put_superblock(layout, uuid, now, at.group, block).is_none() {
                    return refused(at);
                }
                let next = next_stage(Stage::GroupDescriptor, at.group, 0);
                return write_step(next, plan.first, SingleBlockWrite, 0);
            }
            Stage::GroupDescriptor => {
                if u64::from(at.index) >= u64::from(layout.descriptor_blocks.get()) {
                    at = next_stage(Stage::GroupBlockBitmap, at.group, 0);
                    continue;
                }
                // Only this stage reads the descriptor table. Rebuild it here even if Start ran
                // previously, so a resumed write is fully determined by its validated layout.
                if rebuild_descriptors(scratch).is_none() {
                    return refused(at);
                }
                let plan = group_plan(layout, at.group);
                let block = plan
                    .first
                    .wrapping_add(FirstDescriptorBlockOffset)
                    .wrapping_add(u64::from(at.index));
                let source = (ScratchWorkingBlocks + u64::from(at.index)) * BlockBytes;
                let Some(next_index) = at.index.checked_add(1) else {
                    return refused(at);
                };
                let next = next_stage(Stage::GroupDescriptor, at.group, next_index);
                return write_step(next, block, SingleBlockWrite, source);
            }
            Stage::GroupBlockBitmap => {
                let plan = group_plan(layout, at.group);
                let Some(block) = block_at(scratch, 0) else {
                    return refused(at);
                };
                set_group_block_bitmap(&plan, block);
                let next = next_stage(Stage::GroupInodeBitmap, at.group, 0);
                return write_step(next, plan.block_bitmap, SingleBlockWrite, 0);
            }
            Stage::GroupInodeBitmap => {
                let plan = group_plan(layout, at.group);
                let Some(block) = block_at(scratch, 0) else {
                    return refused(at);
                };
                set_group_inode_bitmap(layout, at.group, block);
                let next = next_stage(Stage::GroupInodeTable, at.group, 0);
                return write_step(next, plan.inode_bitmap, SingleBlockWrite, 0);
            }
            Stage::GroupInodeTable => {
                let table_blocks = layout.inode_table_blocks.get();
                if at.index >= table_blocks {
                    let Some(next_group) = at.group.checked_add(1) else {
                        return refused(at);
                    };
                    at = next_stage(Stage::GroupSuperblock, next_group, 0);
                    continue;
                }
                let plan = group_plan(layout, at.group);
                let remaining = table_blocks - at.index;
                let count = remaining.min(ScratchWorkingBlocks as u32);
                let Some(working) = working_bytes(scratch, u64::from(count)) else {
                    return refused(at);
                };
                working.fill(0);
                if at.group == 0 && at.index == 0 {
                    let (root, lost_found) = directory_blocks(layout);
                    let root_mode = RootDirectoryMode;
                    let lost_found_mode = LostFoundDirectoryMode;
                    if initialize_directory_inode(
                        working,
                        inode_offset(Ext2Format::RootInode),
                        root_mode,
                        RootDirectoryLinks,
                        now,
                        root as u32,
                    )
                    .is_none()
                        || initialize_directory_inode(
                            working,
                            inode_offset(ReservedInodes),
                            lost_found_mode,
                            LostFoundDirectoryLinks,
                            now,
                            lost_found as u32,
                        )
                        .is_none()
                    {
                        return refused(at);
                    }
                }
                let Some(next_index) = at.index.checked_add(count) else {
                    return refused(at);
                };
                let next = next_stage(Stage::GroupInodeTable, at.group, next_index);
                return write_step(next, plan.inode_table + u64::from(at.index), count, 0);
            }
            Stage::RootDirectory => {
                let (root, _) = directory_blocks(layout);
                let Some(block) = block_at(scratch, 0) else {
                    return refused(at);
                };
                if put_root_directory(block).is_none() {
                    return refused(at);
                }
                let next = next_stage(Stage::LostFoundDirectory, 0, 0);
                return write_step(next, root, SingleBlockWrite, 0);
            }
            Stage::LostFoundDirectory => {
                let (_, lost_found) = directory_blocks(layout);
                let Some(block) = block_at(scratch, 0) else {
                    return refused(at);
                };
                if put_lost_found_directory(block).is_none() {
                    return refused(at);
                }
                let next = next_stage(Stage::Finished, 0, 0);
                return write_step(next, lost_found, SingleBlockWrite, 0);
            }
            Stage::Finished => {
                return BrkvolExt2FormatStep {
                    cursor: at,
                    action: BrkvolExt2FormatAction::Finished,
                    block: Ext2BlockNumber::new(0),
                    count: Ext2BlockCount::new(0),
                    data_offset_bytes: ByteCount::new(0),
                    result: 0,
                };
            }
        }
    }
}

fn next_stage(stage: Stage, group: u32, index: u32) -> BrkvolExt2FormatCursor {
    BrkvolExt2FormatCursor {
        stage: stage as u32,
        group,
        index,
    }
}

fn write_step(
    cursor: BrkvolExt2FormatCursor,
    block: u64,
    count: u32,
    data_offset_bytes: u64,
) -> BrkvolExt2FormatStep {
    // Unreachable: `validate` admits only groups that start at or before the u32 volume end and whose
    // metadata fits one group, so every block number fits u32.
    let Ok(block) = u32::try_from(block) else {
        return refused(cursor);
    };
    BrkvolExt2FormatStep {
        cursor,
        action: BrkvolExt2FormatAction::Write,
        block: Ext2BlockNumber::new(block),
        count: Ext2BlockCount::new(count),
        data_offset_bytes: ByteCount::new(data_offset_bytes),
        result: 0,
    }
}

/// A step that ends the format with `InvalidLayout` and writes nothing further.
pub fn refused(cursor: BrkvolExt2FormatCursor) -> BrkvolExt2FormatStep {
    BrkvolExt2FormatStep {
        cursor,
        action: BrkvolExt2FormatAction::Finished,
        block: Ext2BlockNumber::new(0),
        count: Ext2BlockCount::new(0),
        data_offset_bytes: ByteCount::new(0),
        result: InvalidLayout,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use brook_shared::file_systems::ext2::Ext2OnDiskLayout::{
        DirectoryEntryHeader, StructureView, Superblock,
    };
    use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
    use brook_shared::units::Ext2GroupCount::Ext2GroupCount;

    /// A test failed to find a view it needed. Tests return it rather than panic (expect is denied).
    #[derive(Debug)]
    struct MissingView;

    type TestResult = Result<(), MissingView>;

    /// Inodes per group these tests use: one inode-table block's worth times 32, so 32 table blocks.
    const TestInodesPerGroup: u32 = 1024;
    /// Blocks of a store that is exactly one group.
    const OneGroupBlocks: u32 = BlocksPerGroup as u32;
    /// Scratch blocks the tests lend: the working area plus room for a few descriptor blocks.
    const TestScratchBlocks: u32 = 48;
    /// The test identity and time.
    const TestUuid: [u8; IdentifierBytes] = [7; IdentifierBytes];
    const TestNow: u32 = 0x5a5a_1234;

    /// The layout the planner gives a one-group store (`BrkvolExt2Plan` of one group, 1024 inodes).
    fn one_group_layout() -> BrkvolExt2Layout {
        BrkvolExt2Layout {
            blocks: Ext2BlockCount::new(OneGroupBlocks),
            groups: Ext2GroupCount::new(1),
            inodes_per_group: TestInodesPerGroup,
            inode_table_blocks: Ext2BlockCount::new(32),
            descriptor_blocks: Ext2BlockCount::new(1),
        }
    }

    /// The layout of a two-group store: group 1 is a backup group too, so its tables shift.
    fn two_group_layout() -> BrkvolExt2Layout {
        BrkvolExt2Layout {
            blocks: Ext2BlockCount::new(2 * OneGroupBlocks),
            groups: Ext2GroupCount::new(2),
            ..one_group_layout()
        }
    }

    fn scratch() -> Vec<u8> {
        vec![0; TestScratchBlocks as usize * ClassicProfile::BlockBytes]
    }

    /// The step at `cursor`, with the scratch the test lends.
    fn step(
        layout: &BrkvolExt2Layout,
        cursor: BrkvolExt2FormatCursor,
        scratch: &mut [u8],
    ) -> BrkvolExt2FormatStep {
        advance(
            layout,
            &TestUuid,
            TestNow,
            TestScratchBlocks,
            cursor,
            scratch,
        )
    }

    #[test]
    fn group_plan_places_metadata_after_the_backup() -> TestResult {
        let plan = group_plan(&one_group_layout(), 0);
        // Group 0: the superblock block, the descriptor block, then the bitmaps and the table.
        assert_eq!(plan.block_bitmap, 2);
        assert_eq!(plan.inode_bitmap, 3);
        assert_eq!(plan.inode_table, 4);
        // The table is 32 blocks, and group 0 keeps its two directory blocks after it.
        assert_eq!(plan.used, 38);
        assert_eq!(plan.end, OneGroupBlocks as u64);
        Ok(())
    }

    #[test]
    fn set_bit_marks_one_bit_and_ignores_a_bit_past_the_map() -> TestResult {
        let mut map = [0u8; 2];
        set_bit(&mut map, 9);
        assert_eq!(map, [0, 0b10]);
        set_bit(&mut map, 100);
        assert_eq!(map, [0, 0b10]);
        Ok(())
    }

    #[test]
    fn validate_refuses_a_short_scratch_and_empty_counts() -> TestResult {
        let layout = one_group_layout();
        assert!(validate(&layout, TestScratchBlocks));
        // The scratch must hold the 16-block working area and the descriptor blocks.
        assert!(!validate(&layout, ScratchWorkingBlocks as u32));
        let empty = BrkvolExt2Layout {
            groups: Ext2GroupCount::new(0),
            ..layout
        };
        assert!(!validate(&empty, TestScratchBlocks));
        Ok(())
    }

    #[test]
    fn descriptor_table_holds_one_entry_per_group() -> TestResult {
        let layout = two_group_layout();
        let mut table = vec![0u8; ClassicProfile::BlockBytes];
        build_descriptor_table(&layout, &mut table).ok_or(MissingView)?;
        let first = StructureView::<GroupDescriptor>::within(&table, 0).ok_or(MissingView)?;
        assert_eq!(first.get(GroupDescriptor::BlockBitmap).get(), 2);
        assert_eq!(first.get(GroupDescriptor::InodeTable).get(), 4);
        // Group 0 keeps 38 blocks for its metadata, so 32730 are free.
        assert_eq!(first.get(GroupDescriptor::FreeBlocksCount), 32730);
        assert_eq!(first.get(GroupDescriptor::UsedDirectoriesCount), 2);
        let second = StructureView::<GroupDescriptor>::within(&table, 32).ok_or(MissingView)?;
        // Group 1 keeps 36 blocks: its backup pair plus the two bitmaps and the table.
        assert_eq!(second.get(GroupDescriptor::FreeBlocksCount), 32732);
        assert_eq!(second.get(GroupDescriptor::UsedDirectoriesCount), 0);
        Ok(())
    }

    #[test]
    fn superblock_block_carries_the_layout_and_the_group_number() -> TestResult {
        let layout = two_group_layout();
        let mut block = [0u8; ClassicProfile::BlockBytes];
        put_superblock(&layout, &TestUuid, TestNow, 1, &mut block).ok_or(MissingView)?;
        let superblock = StructureView::<Superblock>::within(&block, 0).ok_or(MissingView)?;
        assert_eq!(superblock.get(Superblock::Magic), Ext2Format::Magic);
        assert_eq!(superblock.get(Superblock::BlocksCount), OneGroupBlocks * 2);
        assert_eq!(superblock.get(Superblock::BlockGroupNumber), 1);
        assert_eq!(superblock.get(Superblock::Uuid), TestUuid);
        assert_eq!(
            &superblock.get(Superblock::VolumeName)[..VolumeLabel.len()],
            VolumeLabel
        );
        Ok(())
    }

    #[test]
    fn group_zero_superblock_sits_after_the_boot_block() -> TestResult {
        let layout = one_group_layout();
        let mut block = [0xffu8; ClassicProfile::BlockBytes];
        put_superblock(&layout, &TestUuid, TestNow, 0, &mut block).ok_or(MissingView)?;
        // The 1024 bytes before the primary superblock are the boot block: zero.
        assert!(block[..1024].iter().all(|&byte| byte == 0));
        let superblock = StructureView::<Superblock>::within(&block, 1024).ok_or(MissingView)?;
        assert_eq!(superblock.get(Superblock::Magic), Ext2Format::Magic);
        Ok(())
    }

    #[test]
    fn group_bitmap_blocks_mark_metadata_and_reserved_inodes() -> TestResult {
        let layout = one_group_layout();
        let plan = group_plan(&layout, 0);
        let mut block = [0u8; ClassicProfile::BlockBytes];
        set_group_block_bitmap(&plan, &mut block);
        // Blocks 0 to 37 are used (38 with the directories counted from the table end at 36).
        assert_eq!(block[0], 0xff);
        assert_eq!(block[4], 0x3f);
        assert_eq!(block[5], 0);
        let mut inodes = [0u8; ClassicProfile::BlockBytes];
        set_group_inode_bitmap(&layout, 0, &mut inodes);
        // The first eleven inodes are reserved; the 1024 real inodes are free.
        assert_eq!(inodes[0], 0xff);
        assert_eq!(inodes[1], 0x07);
        assert_eq!(inodes[2], 0);
        Ok(())
    }

    #[test]
    fn root_inode_records_a_directory_with_its_block() -> TestResult {
        let mut table = [0u8; ClassicProfile::BlockBytes];
        initialize_directory_inode(
            &mut table,
            inode_offset(Ext2Format::RootInode),
            RootDirectoryMode,
            RootDirectoryLinks,
            TestNow,
            36,
        )
        .ok_or(MissingView)?;
        let inode = StructureView::<Inode>::within(&table, inode_offset(Ext2Format::RootInode))
            .ok_or(MissingView)?;
        assert_eq!(inode.get(Inode::Mode), 0o040755);
        assert_eq!(inode.get(Inode::LinksCount), 3);
        assert_eq!(inode.get(Inode::Size), ClassicProfile::BlockBytes as u32);
        assert_eq!(inode.get(Inode::SectorCount), 8);
        assert_eq!(inode.get(Inode::FirstBlock).get(), 36);
        Ok(())
    }

    #[test]
    fn directory_blocks_hold_dot_entries_and_lost_and_found() -> TestResult {
        let mut root = [0xffu8; ClassicProfile::BlockBytes];
        put_root_directory(&mut root).ok_or(MissingView)?;
        let entry = StructureView::<DirectoryEntryHeader>::within(&root, LostFoundEntryOffset)
            .ok_or(MissingView)?;
        assert_eq!(entry.get(DirectoryEntryHeader::Inode), ReservedInodes);
        assert_eq!(entry.get(DirectoryEntryHeader::NameLength), 10);
        assert_eq!(
            entry.get(DirectoryEntryHeader::RecordLength) as usize,
            ClassicProfile::BlockBytes - LostFoundEntryOffset
        );
        let mut lost_found = [0xffu8; ClassicProfile::BlockBytes];
        put_lost_found_directory(&mut lost_found).ok_or(MissingView)?;
        let parent =
            StructureView::<DirectoryEntryHeader>::within(&lost_found, 12).ok_or(MissingView)?;
        assert_eq!(
            parent.get(DirectoryEntryHeader::Inode),
            Ext2Format::RootInode
        );
        assert_eq!(
            parent.get(DirectoryEntryHeader::RecordLength) as usize,
            ClassicProfile::BlockBytes - 12
        );
        Ok(())
    }

    #[test]
    fn a_one_group_format_writes_in_the_cpp_order() -> TestResult {
        let layout = one_group_layout();
        let mut scratch = scratch();
        let mut cursor = BrkvolExt2FormatCursor::default();
        // Superblock, descriptor, block bitmap, inode bitmap, two table chunks, root, lost+found.
        let expected = [
            (0u64, 1u32, 0u64),
            (1, 1, 16 * ClassicProfile::BlockBytes as u64),
            (2, 1, 0),
            (3, 1, 0),
            (4, 16, 0),
            (20, 16, 0),
            (36, 1, 0),
            (37, 1, 0),
        ];
        for (block, count, offset) in expected {
            let next = step(&layout, cursor, &mut scratch);
            assert_eq!(next.action, BrkvolExt2FormatAction::Write);
            assert_eq!(
                (
                    u64::from(next.block.get()),
                    next.count.get(),
                    next.data_offset_bytes.get()
                ),
                (block, count, offset)
            );
            cursor = next.cursor;
        }
        let end = step(&layout, cursor, &mut scratch);
        assert_eq!(end.action, BrkvolExt2FormatAction::Finished);
        assert_eq!(end.result, 0);
        Ok(())
    }

    #[test]
    fn a_two_group_format_visits_both_groups_in_order() -> TestResult {
        let layout = two_group_layout();
        let mut scratch = scratch();
        let mut cursor = BrkvolExt2FormatCursor::default();
        let mut blocks = Vec::new();
        loop {
            let next = step(&layout, cursor, &mut scratch);
            if next.action != BrkvolExt2FormatAction::Write {
                assert_eq!(next.result, 0);
                break;
            }
            blocks.push(u64::from(next.block.get()));
            cursor = next.cursor;
        }
        // Each group writes superblock, descriptor, two bitmaps and two table chunks: six writes. Group
        // 1's superblock starts at its first block (32768); the two directories come last.
        assert_eq!(blocks[6], OneGroupBlocks as u64);
        assert_eq!(blocks.len(), 6 + 6 + 2);
        Ok(())
    }

    #[test]
    fn advance_refuses_a_scratch_of_the_wrong_length() -> TestResult {
        let layout = one_group_layout();
        let mut short = vec![0u8; ClassicProfile::BlockBytes];
        let refused_step = advance(
            &layout,
            &TestUuid,
            TestNow,
            TestScratchBlocks,
            BrkvolExt2FormatCursor::default(),
            &mut short,
        );
        assert_eq!(refused_step.result, InvalidLayout);
        assert_eq!(refused_step.action, BrkvolExt2FormatAction::Finished);
        Ok(())
    }

    /// Groups in the descriptor-table tests: 200 descriptors of 32 bytes need two blocks.
    const ManyGroups: u32 = 200;
    /// Blocks of a partial second group, so the volume is 40000 blocks and a third group would
    /// start past its end.
    const PartialGroupBlocks: u32 = 7232;
    /// The working area, as the u32 the cursor index counts in.
    const WorkingBlocks: u32 = ScratchWorkingBlocks as u32;

    /// A layout of `groups` whole groups with `descriptor_blocks` descriptor blocks.
    fn whole_groups_layout(groups: u32, descriptor_blocks: u32) -> BrkvolExt2Layout {
        BrkvolExt2Layout {
            blocks: Ext2BlockCount::new(groups * OneGroupBlocks),
            groups: Ext2GroupCount::new(groups),
            descriptor_blocks: Ext2BlockCount::new(descriptor_blocks),
            ..one_group_layout()
        }
    }

    /// The cursor at `stage` of `group`, at stage index `index`.
    fn cursor_at(stage: Stage, group: u32, index: u32) -> BrkvolExt2FormatCursor {
        next_stage(stage, group, index)
    }

    fn assert_refused(step: BrkvolExt2FormatStep) {
        assert_eq!(step.action, BrkvolExt2FormatAction::Finished);
        assert_eq!(step.result, InvalidLayout);
        assert_eq!(
            (
                step.block.get(),
                step.count.get(),
                step.data_offset_bytes.get()
            ),
            (0, 0, 0)
        );
    }

    #[test]
    fn validate_group_extremes_match_the_full_group_walk() -> TestResult {
        for groups in [1, 2, 3, 128, 129, 200, 4096] {
            let last_start = (groups - 1) * OneGroupBlocks;
            for blocks in [
                last_start.saturating_sub(1),
                last_start,
                last_start + 1,
                groups * OneGroupBlocks,
            ] {
                for descriptor_blocks in [1, 2, 32] {
                    for inode_blocks in [
                        1,
                        32,
                        OneGroupBlocks - 1,
                        OneGroupBlocks,
                        OneGroupBlocks + 1,
                    ] {
                        let layout = BrkvolExt2Layout {
                            blocks: Ext2BlockCount::new(blocks),
                            groups: Ext2GroupCount::new(groups),
                            descriptor_blocks: Ext2BlockCount::new(descriptor_blocks),
                            inode_table_blocks: Ext2BlockCount::new(inode_blocks),
                            ..one_group_layout()
                        };
                        let reference = blocks != 0
                            && u64::from(groups) * DescriptorBytes
                                <= u64::from(descriptor_blocks) * BlockBytes
                            && (0..groups).all(|group| {
                                let plan = group_plan(&layout, group);
                                plan.used <= BlocksPerGroup
                                    && plan.end.wrapping_sub(plan.first) <= BlocksPerGroup
                            });
                        assert_eq!(
                            validate(&layout, TestScratchBlocks),
                            reference,
                            "{layout:?}"
                        );
                    }
                }
            }
        }
        Ok(())
    }

    #[test]
    fn validate_refuses_a_descriptor_table_larger_than_its_blocks() -> TestResult {
        // 200 descriptors need two blocks: one block is refused, two pass.
        assert!(!validate(
            &whole_groups_layout(ManyGroups, 1),
            TestScratchBlocks
        ));
        assert!(validate(
            &whole_groups_layout(ManyGroups, 2),
            TestScratchBlocks
        ));
        Ok(())
    }

    #[test]
    fn validate_refuses_a_group_that_starts_past_the_volume_end() -> TestResult {
        // 40000 blocks hold group 0 and part of group 1; a third group would start at 65536.
        let partial_second_group = BrkvolExt2Layout {
            blocks: Ext2BlockCount::new(OneGroupBlocks + PartialGroupBlocks),
            groups: Ext2GroupCount::new(2),
            ..one_group_layout()
        };
        assert!(validate(&partial_second_group, TestScratchBlocks));
        let group_past_the_end = BrkvolExt2Layout {
            groups: Ext2GroupCount::new(3),
            ..partial_second_group
        };
        assert!(!validate(&group_past_the_end, TestScratchBlocks));
        Ok(())
    }

    #[test]
    fn validate_refuses_metadata_longer_than_a_group() -> TestResult {
        let oversized_table = BrkvolExt2Layout {
            inode_table_blocks: Ext2BlockCount::new(OneGroupBlocks),
            ..one_group_layout()
        };
        assert!(!validate(&oversized_table, TestScratchBlocks));
        Ok(())
    }

    #[test]
    fn group_zero_metadata_refuses_a_later_group_cursor_that_is_otherwise_valid() -> TestResult {
        // The inode table fits group 2 exactly, but not group zero with its backup and directories.
        // The cursor is valid for group 2's block bitmap, so only group zero's metadata refuses it.
        let oversized_group_zero = BrkvolExt2Layout {
            inode_table_blocks: Ext2BlockCount::new(OneGroupBlocks - 2),
            groups: Ext2GroupCount::new(3),
            blocks: Ext2BlockCount::new(3 * OneGroupBlocks),
            ..one_group_layout()
        };
        assert!(group_plan(&oversized_group_zero, 0).used > BlocksPerGroup);
        assert_eq!(group_plan(&oversized_group_zero, 2).used, BlocksPerGroup);
        let cursor = cursor_at(Stage::GroupBlockBitmap, 2, 0);
        assert!(cursor_valid(
            Stage::GroupBlockBitmap,
            cursor,
            &oversized_group_zero
        ));
        let mut scratch = scratch();
        let refused_step = step(&oversized_group_zero, cursor, &mut scratch);
        assert_refused(refused_step);
        assert_eq!(refused_step.cursor, cursor);
        // The same cursor under a layout whose group zero fits writes the group's block bitmap.
        let fitting = whole_groups_layout(3, 1);
        assert_eq!(
            step(&fitting, cursor, &mut scratch).action,
            BrkvolExt2FormatAction::Write
        );
        Ok(())
    }

    #[test]
    fn a_refused_layout_finishes_before_any_write() -> TestResult {
        let mut scratch = scratch();
        let group_past_the_end = BrkvolExt2Layout {
            blocks: Ext2BlockCount::new(OneGroupBlocks + PartialGroupBlocks),
            groups: Ext2GroupCount::new(3),
            ..one_group_layout()
        };
        for layout in [whole_groups_layout(ManyGroups, 1), group_past_the_end] {
            assert_refused(step(
                &layout,
                BrkvolExt2FormatCursor::default(),
                &mut scratch,
            ));
        }
        Ok(())
    }

    #[test]
    fn a_forged_descriptor_index_past_the_scratch_is_refused() -> TestResult {
        let descriptor_blocks = TestScratchBlocks - WorkingBlocks;
        let layout = whole_groups_layout(1, descriptor_blocks);
        let mut scratch = scratch();
        let last = cursor_at(Stage::GroupDescriptor, 0, descriptor_blocks - 1);
        let next = step(&layout, last, &mut scratch);
        assert_eq!(next.action, BrkvolExt2FormatAction::Write);
        assert_eq!(
            next.data_offset_bytes.get(),
            u64::from(TestScratchBlocks - 1) * BlockBytes
        );
        assert_refused(step(
            &layout,
            cursor_at(Stage::GroupDescriptor, 0, descriptor_blocks + 1),
            &mut scratch,
        ));
        assert_refused(step(
            &whole_groups_layout(1, descriptor_blocks + 1),
            last,
            &mut scratch,
        ));
        Ok(())
    }

    #[test]
    fn later_stages_refuse_invalid_layouts_before_changing_scratch() -> TestResult {
        let mut scratch = scratch();
        scratch.fill(0xa5);
        let before = scratch.clone();
        let invalid = BrkvolExt2Layout {
            groups: Ext2GroupCount::new(0),
            ..one_group_layout()
        };
        for &stage in AllStages {
            assert_refused(step(&invalid, cursor_at(stage, 0, 0), &mut scratch));
            assert_eq!(scratch, before);
        }
        Ok(())
    }

    #[test]
    fn descriptor_write_is_rebuilt_when_later_call_has_fresh_scratch() -> TestResult {
        let layout = one_group_layout();
        let mut initial = scratch();
        let first = step(&layout, BrkvolExt2FormatCursor::default(), &mut initial);
        assert_eq!(first.action, BrkvolExt2FormatAction::Write);
        let expected = step(&layout, first.cursor, &mut initial);
        let mut fresh = scratch();
        let actual = step(&layout, first.cursor, &mut fresh);
        assert_eq!(actual, expected);
        assert_eq!(actual.action, BrkvolExt2FormatAction::Write);
        let offset = usize::try_from(actual.data_offset_bytes.get()).map_err(|_| MissingView)?;
        assert_eq!(
            fresh[offset..offset + ClassicProfile::BlockBytes],
            initial[offset..offset + ClassicProfile::BlockBytes]
        );
        assert!(
            fresh[offset..offset + ClassicProfile::BlockBytes]
                .iter()
                .any(|&byte| byte != 0)
        );
        Ok(())
    }

    #[test]
    fn cursor_indices_must_match_the_stage() -> TestResult {
        let layout = two_group_layout();
        let mut scratch = scratch();
        for cursor in [
            cursor_at(Stage::Start, 1, 0),
            cursor_at(Stage::GroupSuperblock, 3, 0),
            cursor_at(Stage::GroupBlockBitmap, 0, 1),
            cursor_at(Stage::GroupInodeBitmap, 0, 1),
            cursor_at(Stage::GroupInodeTable, 0, 1),
            cursor_at(Stage::RootDirectory, 1, 0),
            cursor_at(Stage::LostFoundDirectory, 0, 1),
            cursor_at(Stage::Finished, 1, 0),
        ] {
            assert_refused(step(&layout, cursor, &mut scratch));
        }
        Ok(())
    }

    #[test]
    fn a_forged_group_past_the_layout_is_refused_without_overflow() -> TestResult {
        let layout = one_group_layout();
        let mut scratch = scratch();
        for stage in [
            Stage::GroupDescriptor,
            Stage::GroupBlockBitmap,
            Stage::GroupInodeBitmap,
            Stage::GroupInodeTable,
        ] {
            assert_refused(step(&layout, cursor_at(stage, 1, 0), &mut scratch));
            // u32::MAX at the end of an inode table used to overflow the move to the next group.
            assert_refused(step(
                &layout,
                cursor_at(stage, u32::MAX, u32::MAX),
                &mut scratch,
            ));
        }
        Ok(())
    }

    #[test]
    fn only_the_per_group_write_stages_belong_to_a_group() -> TestResult {
        let belonging: Vec<Stage> = AllStages
            .iter()
            .copied()
            .filter(|stage| stage.belongs_to_a_group())
            .collect();
        assert_eq!(
            belonging,
            [
                Stage::GroupDescriptor,
                Stage::GroupBlockBitmap,
                Stage::GroupInodeBitmap,
                Stage::GroupInodeTable
            ]
        );
        Ok(())
    }

    #[test]
    fn write_fits_only_inside_the_scratch() -> TestResult {
        let scratch_bytes = TestScratchBlocks as usize * ClassicProfile::BlockBytes;
        let ending_at = |offset: u64, count: u32| {
            write_step(BrkvolExt2FormatCursor::default(), 0, count, offset)
        };
        assert!(write_fits(
            &ending_at(
                (u64::from(TestScratchBlocks - WorkingBlocks)) * BlockBytes,
                WorkingBlocks
            ),
            scratch_bytes
        ));
        assert!(!write_fits(
            &ending_at(
                (u64::from(TestScratchBlocks - WorkingBlocks + 1)) * BlockBytes,
                WorkingBlocks
            ),
            scratch_bytes
        ));
        assert!(!write_fits(&ending_at(u64::MAX, 1), scratch_bytes));
        Ok(())
    }

    #[test]
    fn an_undecodable_stage_finishes_with_invalid_layout() -> TestResult {
        let layout = one_group_layout();
        let mut scratch = scratch();
        let cursor = BrkvolExt2FormatCursor {
            stage: 99,
            group: 0,
            index: 0,
        };
        let next = step(&layout, cursor, &mut scratch);
        assert_eq!(next.result, InvalidLayout);
        assert_eq!(next.action, BrkvolExt2FormatAction::Finished);
        Ok(())
    }
}
