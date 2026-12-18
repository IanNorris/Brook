//! The ext2 on-disk layout for Brook's classic profile, the one shared definition the ext2 ports
//! (#44 geometry, #45 brkvol format, #48 TRIM plan) read and write through. It holds three
//! separate things:
//! - `Ext2Format`: values the ext2 format itself defines (magic, states, feature bits, reserved
//!   inode numbers, the directory file type).
//! - `ClassicProfile`: the one profile Brook formats and admits (4 KiB blocks, 32768 blocks per
//!   group, 128-byte inodes, 32-byte descriptors) and its admitted feature words. A later profile
//!   adds a sibling item and leaves the format alone.
//! - The structures (`Superblock`, `GroupDescriptor`, `Inode`, `DirectoryEntryHeader`), each with
//!   fields typed by structure and width. A field is read or written only through a view of its
//!   own structure, built once from bytes of exactly that structure's size, so get and put cannot
//!   fail and no raw offset leaves this module.
//!
//! Views cover initialised bytes only, never `MaybeUninit`: every C++ write path zero-fills its
//! block before building in it, so a port assembles each block in initialised scratch the caller
//! lends (today's `scratch, scratchBlocks`) and builds a superblock in place, at its
//! `SuperblockPosition`, never as a 1024-byte stack plan. Plans hold only what is checked before
//! writing (arithmetic and `DirectoryEntryPlan`s).
//!
//! Brook policy (group limits, minimum sizes, scratch sizes, permissions, labels) and group
//! arithmetic (sparse_super backups, group bounds) stay in the ports and in #44's geometry.
//! No unsafe, no exports: the C++ keeps its own numerals until each cutover, and the loader can
//! use this crate later (src/bootloader is untouched).
//! Concepts and the field table with Linux names: docs/os-concepts/ext2-on-disk-layout.md.
//! Design: task #95 (N918, N933; Fable N928).
#![forbid(unsafe_code)]

use core::marker::PhantomData;
use core::mem::size_of;
use core::ops::Range;

use crate::units::ByteCount::SectorSize;
use crate::units::Ext2BlockNumber::Ext2BlockNumber;

// --- The format ------------------------------------------------------------------------------

/// Values defined by the ext2 format, whatever the profile. Modules rather than unit structs so
/// cbindgen, which emits a dependency's associated constants, keeps them out of the C header.
#[allow(non_snake_case)]
pub mod Ext2Format {
    use crate::units::ByteCount::ByteCount;

    /// `s_magic`.
    pub const Magic: u16 = 0xef53;
    /// `s_state`: unmounted cleanly.
    pub const StateClean: u16 = 1;
    /// `s_state`: errors were detected.
    pub const StateErrorsDetected: u16 = 2;
    /// Every defined `s_state` bit; any other bit set is not a state ext2 knows.
    pub const StateKnownBits: u16 = StateClean | StateErrorsDetected;
    /// `s_errors`: continue after an error.
    pub const ErrorsContinue: u16 = 1;
    /// `s_rev_level`: the dynamic revision, which has `s_first_ino`, `s_inode_size` and features.
    pub const RevisionDynamic: u32 = 1;
    /// `s_creator_os`: Linux.
    pub const CreatorOsLinux: u32 = 0;
    /// `s_max_mnt_count` of 0xffff (-1 as a signed 16-bit value): never force a check by count.
    pub const MaximumMountCountNever: u16 = 0xffff;
    /// `s_feature_incompat`: directory entries carry a file type.
    pub const FeatureIncompatibleFileType: u32 = 0x2;
    /// `s_feature_ro_compat`: superblock backups only in groups 0, 1 and powers of 3, 5 and 7.
    pub const FeatureReadOnlyCompatibleSparseSuper: u32 = 0x1;
    /// `s_feature_ro_compat`: files may be larger than 2 GiB.
    pub const FeatureReadOnlyCompatibleLargeFile: u32 = 0x2;
    /// Inode numbers start at 1; inode N is entry N - 1 of the inode tables.
    pub const FirstInodeNumber: u32 = 1;
    /// The root directory's inode.
    pub const RootInode: u32 = 2;
    /// The first inode not reserved by the format, `s_first_ino` (lost+found by convention).
    pub const FirstNonReservedInode: u32 = 11;
    /// `file_type` of a directory entry that names a directory.
    pub const DirectoryFileType: u8 = 2;
    /// The `i_mode` type bits of a directory (S_IFDIR).
    pub const ModeDirectory: u16 = 0o040000;
    /// A directory entry's fixed header: inode, record length, name length, file type.
    pub const DirectoryEntryHeaderBytes: usize = 8;
    /// Directory entries start on, and their record lengths are multiples of, four bytes.
    pub const DirectoryEntryAlignment: usize = 4;
    /// `name_len` is one byte.
    pub const NameMaximumBytes: usize = 255;
    /// The superblock always starts 1024 bytes into the volume, whatever the block size.
    pub const SuperblockDiskOffset: ByteCount = ByteCount::new(1024);
    /// The superblock's size on disk.
    pub const SuperblockBytes: usize = 1024;

    /// Where inode `inode_number` sits within the inode tables, for inodes of `inode_bytes`.
    /// None for inode 0, which does not exist, or when the offset does not fit.
    pub fn inode_table_offset(inode_number: u32, inode_bytes: usize) -> Option<usize> {
        let index = inode_number.checked_sub(FirstInodeNumber)?;
        usize::try_from(index).ok()?.checked_mul(inode_bytes)
    }
}

// --- The classic profile ---------------------------------------------------------------------

/// The three ext2 feature words of a superblock.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FeatureWords {
    pub compatible: u32,
    pub incompatible: u32,
    pub read_only_compatible: u32,
}

/// Brook's classic ext2 profile: what `mke2fs -t ext2 -b 4096 -I 128
/// -O none,filetype,sparse_super,large_file` produces, which Brook both formats and admits.
#[allow(non_snake_case)]
pub mod ClassicProfile {
    use super::{Ext2Format, FeatureWords};
    use crate::units::ByteCount::ByteCount;
    use crate::units::Ext2BlockNumber::Ext2BlockNumber;
    use crate::units::SectorCount::SectorCount;

    /// Block size.
    pub const BlockBytes: usize = 4096;
    /// `s_log_block_size`: the block size is 1024 shifted left by this.
    pub const LogBlockSize: u32 = 2;
    /// The smallest block size ext2 has, the base `s_log_block_size` shifts.
    pub const MinimumBlockBytes: usize = 1024;
    /// `s_blocks_per_group`, and `s_frags_per_group` (fragments are blocks here).
    pub const BlocksPerGroup: u32 = 32768;
    /// `s_log_frag_size`: fragments are as large as blocks.
    pub const LogFragmentSize: u32 = LogBlockSize;
    /// `s_inode_size`.
    pub const InodeBytes: usize = 128;
    /// Classic group descriptors, without the 64-bit extension.
    pub const DescriptorBytes: usize = 32;
    /// `s_first_data_block`: with blocks over 1 KiB the superblock lives inside block 0.
    pub const FirstDataBlock: Ext2BlockNumber = Ext2BlockNumber::new(0);
    /// `s_reserved_gdt_blocks`: no blocks reserved for growing the descriptor table.
    pub const ReservedDescriptorBlocks: u16 = 0;
    /// Inodes in one inode-table block.
    pub const InodesPerTableBlock: u32 = 32;
    /// Group descriptors in one descriptor-table block.
    pub const DescriptorsPerBlock: u32 = 128;
    /// Sectors in one block.
    pub const SectorsPerBlock: SectorCount = SectorCount::new(8);
    /// The block size as a byte count.
    pub const BlockSize: ByteCount = ByteCount::new(4096);
    /// The feature words admitted and written: no compatible features, file types in directory
    /// entries, sparse superblock backups and large files. One set in the C++ too: admitted at
    /// large_ext2_geometry.h:43-44, written at brkvol_ext2_format.h:176-177 (compatible left 0),
    /// and ext2_trim_plan.h:166 admits only through LargeExt2ClassifyHeader.
    pub const AdmittedFeatures: FeatureWords = FeatureWords {
        compatible: 0,
        incompatible: Ext2Format::FeatureIncompatibleFileType,
        read_only_compatible: Ext2Format::FeatureReadOnlyCompatibleSparseSuper
            | Ext2Format::FeatureReadOnlyCompatibleLargeFile,
    };
}

// The profile's sizes agree with each other.
const _: () = assert!(
    ClassicProfile::MinimumBlockBytes << ClassicProfile::LogBlockSize == ClassicProfile::BlockBytes
);
const _: () = assert!(ClassicProfile::BlockSize.get() == ClassicProfile::BlockBytes as u64);
const _: () = assert!(
    ClassicProfile::InodesPerTableBlock as usize * ClassicProfile::InodeBytes
        == ClassicProfile::BlockBytes
);
const _: () = assert!(
    ClassicProfile::DescriptorsPerBlock as usize * ClassicProfile::DescriptorBytes
        == ClassicProfile::BlockBytes
);
const _: () = assert!(
    ClassicProfile::SectorsPerBlock.get() * SectorSize.get() == ClassicProfile::BlockSize.get()
);
// Bitmaps are one block each, so a group has at most one block's worth of bits.
const _: () = assert!(
    ClassicProfile::BlocksPerGroup as usize == ClassicProfile::BlockBytes * u8::BITS as usize
);
// With first data block 0 the primary superblock fits in block 0, after the boot block.
const _: () = assert!(
    Ext2Format::SuperblockDiskOffset.get() as usize + Ext2Format::SuperblockBytes
        <= ClassicProfile::BlockBytes
);

/// One classic-profile block.
pub type Ext2Block = [u8; ClassicProfile::BlockBytes];

/// Where a superblock copy sits in the block that holds it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SuperblockPosition {
    /// Group 0's primary copy, after the 1024-byte boot block inside block 0.
    PrimaryAfterBootBlock,
    /// A sparse_super backup at the start of its group's first block.
    BackupAtBlockStart,
}

impl SuperblockPosition {
    pub const fn offset_in_block(self) -> usize {
        match self {
            Self::PrimaryAfterBootBlock => Ext2Format::SuperblockDiskOffset.get() as usize,
            Self::BackupAtBlockStart => 0,
        }
    }

    /// The superblock copy inside `block`. Always Some: both positions leave the whole
    /// superblock inside one block (checked at compile time above); the Option only reflects
    /// that slicing is checked.
    pub fn view_mut(self, block: &mut Ext2Block) -> Option<StructureViewMut<'_, Superblock>> {
        StructureViewMut::within(block, self.offset_in_block())
    }

    /// Read-only form of `view_mut`.
    pub fn view(self, block: &Ext2Block) -> Option<StructureView<'_, Superblock>> {
        StructureView::within(block, self.offset_in_block())
    }
}

// --- Structures and their fields -------------------------------------------------------------

/// An on-disk structure with a fixed size. Fields and views are typed by it.
pub trait Ext2Structure {
    const Bytes: usize;
}

/// The superblock (Linux `struct ext2_super_block`).
#[derive(Clone, Copy)]
pub enum Superblock {}
/// A classic 32-byte group descriptor (`struct ext2_group_desc`).
#[derive(Clone, Copy)]
pub enum GroupDescriptor {}
/// The classic 128-byte inode (`struct ext2_inode`).
#[derive(Clone, Copy)]
pub enum Inode {}
/// The fixed 8-byte head of a directory entry (`struct ext2_dir_entry_2` before `name`).
#[derive(Clone, Copy)]
pub enum DirectoryEntryHeader {}

impl Ext2Structure for Superblock {
    const Bytes: usize = Ext2Format::SuperblockBytes;
}
impl Ext2Structure for GroupDescriptor {
    const Bytes: usize = ClassicProfile::DescriptorBytes;
}
impl Ext2Structure for Inode {
    const Bytes: usize = ClassicProfile::InodeBytes;
}
impl Ext2Structure for DirectoryEntryHeader {
    const Bytes: usize = Ext2Format::DirectoryEntryHeaderBytes;
}

/// A little-endian field holding a `V` at a fixed offset in structure `S`. Typed by both, so a
/// descriptor field cannot be read from a superblock and a 16-bit field cannot take a 32-bit
/// value. Only this module creates fields, and `at` refuses at compile time a field that does
/// not fit `S`, which is what makes every view access infallible.
#[derive(Clone, Copy)]
pub struct Field<S, V> {
    offset: usize,
    marker: PhantomData<(S, V)>,
}

impl<S: Ext2Structure, V: FieldValue> Field<S, V> {
    const fn at(offset: usize) -> Self {
        assert!(
            offset + V::Width <= S::Bytes,
            "an ext2 field must fit its structure"
        );
        Self {
            offset,
            marker: PhantomData,
        }
    }

    /// Where the field starts and ends, for the overlap check.
    const fn span(self) -> FieldSpan {
        FieldSpan {
            start: self.offset,
            end: self.offset + V::Width,
        }
    }

    /// The field's bytes within its structure; never overflows, as `at` proved it fits.
    fn range(self) -> Range<usize> {
        self.offset..self.offset + V::Width
    }
}

/// A one-byte field.
pub type Field8<S> = Field<S, u8>;
/// A two-byte little-endian field.
pub type Field16<S> = Field<S, u16>;
/// A four-byte little-endian field.
pub type Field32<S> = Field<S, u32>;
/// A four-byte block pointer, read and written as an `Ext2BlockNumber`.
pub type BlockField<S> = Field<S, Ext2BlockNumber>;
/// The 16 bytes of a uuid or a volume name.
pub type IdentifierField<S> = Field<S, [u8; IdentifierBytes]>;

/// Bytes in `s_uuid` and `s_volume_name`.
pub const IdentifierBytes: usize = 16;

impl Superblock {
    pub const InodesCount: Field32<Self> = Field::at(0);
    pub const BlocksCount: Field32<Self> = Field::at(4);
    pub const ReservedBlocksCount: Field32<Self> = Field::at(8);
    pub const FreeBlocksCount: Field32<Self> = Field::at(12);
    pub const FreeInodesCount: Field32<Self> = Field::at(16);
    pub const FirstDataBlock: BlockField<Self> = Field::at(20);
    pub const LogBlockSize: Field32<Self> = Field::at(24);
    pub const LogFragmentSize: Field32<Self> = Field::at(28);
    pub const BlocksPerGroup: Field32<Self> = Field::at(32);
    pub const FragmentsPerGroup: Field32<Self> = Field::at(36);
    pub const InodesPerGroup: Field32<Self> = Field::at(40);
    pub const MountTime: Field32<Self> = Field::at(44);
    pub const WriteTime: Field32<Self> = Field::at(48);
    pub const MountCount: Field16<Self> = Field::at(52);
    pub const MaximumMountCount: Field16<Self> = Field::at(54);
    pub const Magic: Field16<Self> = Field::at(56);
    pub const State: Field16<Self> = Field::at(58);
    pub const Errors: Field16<Self> = Field::at(60);
    pub const MinorRevisionLevel: Field16<Self> = Field::at(62);
    pub const LastCheckTime: Field32<Self> = Field::at(64);
    pub const CheckInterval: Field32<Self> = Field::at(68);
    pub const CreatorOs: Field32<Self> = Field::at(72);
    pub const RevisionLevel: Field32<Self> = Field::at(76);
    pub const DefaultReservedUserId: Field16<Self> = Field::at(80);
    pub const DefaultReservedGroupId: Field16<Self> = Field::at(82);
    pub const FirstInode: Field32<Self> = Field::at(84);
    pub const InodeSize: Field16<Self> = Field::at(88);
    pub const BlockGroupNumber: Field16<Self> = Field::at(90);
    pub const FeatureCompatible: Field32<Self> = Field::at(92);
    pub const FeatureIncompatible: Field32<Self> = Field::at(96);
    pub const FeatureReadOnlyCompatible: Field32<Self> = Field::at(100);
    pub const Uuid: IdentifierField<Self> = Field::at(104);
    pub const VolumeName: IdentifierField<Self> = Field::at(120);
    pub const ReservedDescriptorBlocks: Field16<Self> = Field::at(206);
}

impl GroupDescriptor {
    pub const BlockBitmap: BlockField<Self> = Field::at(0);
    pub const InodeBitmap: BlockField<Self> = Field::at(4);
    pub const InodeTable: BlockField<Self> = Field::at(8);
    pub const FreeBlocksCount: Field16<Self> = Field::at(12);
    pub const FreeInodesCount: Field16<Self> = Field::at(14);
    pub const UsedDirectoriesCount: Field16<Self> = Field::at(16);
}

impl Inode {
    pub const Mode: Field16<Self> = Field::at(0);
    pub const Size: Field32<Self> = Field::at(4);
    pub const AccessTime: Field32<Self> = Field::at(8);
    pub const ChangeTime: Field32<Self> = Field::at(12);
    pub const ModificationTime: Field32<Self> = Field::at(16);
    pub const LinksCount: Field16<Self> = Field::at(26);
    /// `i_blocks`: the space used, in 512-byte sectors, not in blocks.
    pub const SectorCount: Field32<Self> = Field::at(28);
    /// `i_block[0]`, the first direct block pointer.
    pub const FirstBlock: BlockField<Self> = Field::at(40);
}

impl DirectoryEntryHeader {
    pub const Inode: Field32<Self> = Field::at(0);
    pub const RecordLength: Field16<Self> = Field::at(4);
    pub const NameLength: Field8<Self> = Field::at(6);
    pub const FileType: Field8<Self> = Field::at(7);
}

/// Where a field starts and ends within its structure.
#[derive(Clone, Copy)]
struct FieldSpan {
    start: usize,
    end: usize,
}

/// True when the spans are in order, do not overlap and end within `bytes`.
const fn spans_fit(spans: &[FieldSpan], bytes: usize) -> bool {
    let mut index = 0;
    let mut previous_end = 0;
    while index < spans.len() {
        let span = spans[index];
        if span.start < previous_end || span.end > bytes {
            return false;
        }
        previous_end = span.end;
        index += 1;
    }
    true
}

// Every field of each structure, in order: sorted, disjoint and inside the structure.
const SuperblockSpans: &[FieldSpan] = &[
    Superblock::InodesCount.span(),
    Superblock::BlocksCount.span(),
    Superblock::ReservedBlocksCount.span(),
    Superblock::FreeBlocksCount.span(),
    Superblock::FreeInodesCount.span(),
    Superblock::FirstDataBlock.span(),
    Superblock::LogBlockSize.span(),
    Superblock::LogFragmentSize.span(),
    Superblock::BlocksPerGroup.span(),
    Superblock::FragmentsPerGroup.span(),
    Superblock::InodesPerGroup.span(),
    Superblock::MountTime.span(),
    Superblock::WriteTime.span(),
    Superblock::MountCount.span(),
    Superblock::MaximumMountCount.span(),
    Superblock::Magic.span(),
    Superblock::State.span(),
    Superblock::Errors.span(),
    Superblock::MinorRevisionLevel.span(),
    Superblock::LastCheckTime.span(),
    Superblock::CheckInterval.span(),
    Superblock::CreatorOs.span(),
    Superblock::RevisionLevel.span(),
    Superblock::DefaultReservedUserId.span(),
    Superblock::DefaultReservedGroupId.span(),
    Superblock::FirstInode.span(),
    Superblock::InodeSize.span(),
    Superblock::BlockGroupNumber.span(),
    Superblock::FeatureCompatible.span(),
    Superblock::FeatureIncompatible.span(),
    Superblock::FeatureReadOnlyCompatible.span(),
    Superblock::Uuid.span(),
    Superblock::VolumeName.span(),
    Superblock::ReservedDescriptorBlocks.span(),
];
const GroupDescriptorSpans: &[FieldSpan] = &[
    GroupDescriptor::BlockBitmap.span(),
    GroupDescriptor::InodeBitmap.span(),
    GroupDescriptor::InodeTable.span(),
    GroupDescriptor::FreeBlocksCount.span(),
    GroupDescriptor::FreeInodesCount.span(),
    GroupDescriptor::UsedDirectoriesCount.span(),
];
const InodeSpans: &[FieldSpan] = &[
    Inode::Mode.span(),
    Inode::Size.span(),
    Inode::AccessTime.span(),
    Inode::ChangeTime.span(),
    Inode::ModificationTime.span(),
    Inode::LinksCount.span(),
    Inode::SectorCount.span(),
    Inode::FirstBlock.span(),
];
const DirectoryEntryHeaderSpans: &[FieldSpan] = &[
    DirectoryEntryHeader::Inode.span(),
    DirectoryEntryHeader::RecordLength.span(),
    DirectoryEntryHeader::NameLength.span(),
    DirectoryEntryHeader::FileType.span(),
];
const _: () = assert!(spans_fit(SuperblockSpans, Superblock::Bytes));
const _: () = assert!(spans_fit(GroupDescriptorSpans, GroupDescriptor::Bytes));
const _: () = assert!(spans_fit(InodeSpans, Inode::Bytes));
const _: () = assert!(spans_fit(
    DirectoryEntryHeaderSpans,
    DirectoryEntryHeader::Bytes
));
// The directory entry header ends exactly where the name starts.
const _: () =
    assert!(DirectoryEntryHeader::FileType.span().end == Ext2Format::DirectoryEntryHeaderBytes);

// --- Views -----------------------------------------------------------------------------------

/// A field's value type and its little-endian encoding.
pub trait FieldValue: Copy {
    /// Bytes the value takes on disk.
    const Width: usize;
    /// What an all-zero field holds. A view returns it only if its size invariant were broken,
    /// which `Field::at` and the view constructors rule out.
    const Zero: Self;
    /// None unless `bytes` is exactly `Width` long.
    fn decode(bytes: &[u8]) -> Option<Self>;
    /// Writes the value into `bytes`, which is exactly `Width` long.
    fn encode(self, bytes: &mut [u8]);
}

fn copy_into(target: &mut [u8], source: &[u8]) {
    for (byte, value) in target.iter_mut().zip(source) {
        *byte = *value;
    }
}

macro_rules! little_endian_field_value {
    ($($integer:ty),*) => {$(
        impl FieldValue for $integer {
            const Width: usize = size_of::<$integer>();
            const Zero: Self = 0;
            fn decode(bytes: &[u8]) -> Option<Self> {
                bytes.try_into().ok().map(<$integer>::from_le_bytes)
            }
            fn encode(self, bytes: &mut [u8]) {
                copy_into(bytes, &self.to_le_bytes());
            }
        }
    )*};
}
little_endian_field_value!(u8, u16, u32);

impl FieldValue for Ext2BlockNumber {
    const Width: usize = size_of::<u32>();
    const Zero: Self = Ext2BlockNumber::new(0);
    fn decode(bytes: &[u8]) -> Option<Self> {
        u32::decode(bytes).map(Ext2BlockNumber::new)
    }
    fn encode(self, bytes: &mut [u8]) {
        self.get().encode(bytes);
    }
}

impl FieldValue for [u8; IdentifierBytes] {
    const Width: usize = IdentifierBytes;
    const Zero: Self = [0; IdentifierBytes];
    fn decode(bytes: &[u8]) -> Option<Self> {
        bytes.try_into().ok()
    }
    fn encode(self, bytes: &mut [u8]) {
        copy_into(bytes, &self);
    }
}

/// Read access to exactly one structure `S`.
pub struct StructureView<'a, S> {
    bytes: &'a [u8],
    structure: PhantomData<S>,
}

impl<'a, S: Ext2Structure> StructureView<'a, S> {
    /// A view of `bytes`, which must be exactly one `S`.
    pub fn new(bytes: &'a [u8]) -> Option<Self> {
        (bytes.len() == S::Bytes).then_some(Self {
            bytes,
            structure: PhantomData,
        })
    }

    /// The `S` starting `offset` bytes into `bytes`. None when it does not fit.
    pub fn within(bytes: &'a [u8], offset: usize) -> Option<Self> {
        let end = offset.checked_add(S::Bytes)?;
        Self::new(bytes.get(offset..end)?)
    }

    pub fn get<V: FieldValue>(&self, field: Field<S, V>) -> V {
        self.bytes
            .get(field.range())
            .and_then(V::decode)
            .unwrap_or(V::Zero)
    }
}

/// Read and write access to exactly one structure `S`. Puts are infallible: the view's size was
/// checked once, when it was made.
pub struct StructureViewMut<'a, S> {
    bytes: &'a mut [u8],
    structure: PhantomData<S>,
}

impl<'a, S: Ext2Structure> StructureViewMut<'a, S> {
    /// A view of `bytes`, which must be exactly one `S`.
    pub fn new(bytes: &'a mut [u8]) -> Option<Self> {
        (bytes.len() == S::Bytes).then_some(Self {
            bytes,
            structure: PhantomData,
        })
    }

    /// The `S` starting `offset` bytes into `bytes`. None when it does not fit.
    pub fn within(bytes: &'a mut [u8], offset: usize) -> Option<Self> {
        let end = offset.checked_add(S::Bytes)?;
        Self::new(bytes.get_mut(offset..end)?)
    }

    pub fn get<V: FieldValue>(&self, field: Field<S, V>) -> V {
        self.bytes
            .get(field.range())
            .and_then(V::decode)
            .unwrap_or(V::Zero)
    }

    pub fn put<V: FieldValue>(&mut self, field: Field<S, V>, value: V) {
        if let Some(target) = self.bytes.get_mut(field.range()) {
            value.encode(target);
        }
    }

    /// Writes the low 16 bits of `value`, dropping the rest, exactly as the C++ `Put16` of a
    /// 32-bit value did. The narrowing is part of the recorded bytes and must be kept (Fable
    /// N634 on #45: a group's free block count written to a 16-bit field).
    pub fn put_low_bits_16(&mut self, field: Field16<S>, value: u32) {
        let [lowest, second, ..] = value.to_le_bytes();
        self.put(field, u16::from_le_bytes([lowest, second]));
    }

    /// Writes the low 32 bits of `value`, as the C++ `uint32_t(freeBlocks)` did (N634).
    pub fn put_low_bits_32(&mut self, field: Field32<S>, value: u64) {
        let [lowest, second, third, fourth, ..] = value.to_le_bytes();
        self.put(field, u32::from_le_bytes([lowest, second, third, fourth]));
    }
}

// --- Directory entries -----------------------------------------------------------------------

/// A directory entry at the start of `bytes`, which run to the end of its block.
pub struct DirectoryEntryView<'a> {
    bytes: &'a [u8],
}

impl<'a> DirectoryEntryView<'a> {
    /// None when fewer bytes remain than the fixed header.
    pub fn new(bytes: &'a [u8]) -> Option<Self> {
        (bytes.len() >= Ext2Format::DirectoryEntryHeaderBytes).then_some(Self { bytes })
    }

    pub fn header(&self) -> Option<StructureView<'a, DirectoryEntryHeader>> {
        StructureView::within(self.bytes, 0)
    }

    /// The entry's name: `name_len` bytes after the header. None unless the header, the name
    /// and the record all fit: 8 + name_len <= rec_len <= the bytes left in the block.
    pub fn name(&self) -> Option<&'a [u8]> {
        let header = self.header()?;
        let name_length = usize::from(header.get(DirectoryEntryHeader::NameLength));
        let record_length = usize::from(header.get(DirectoryEntryHeader::RecordLength));
        let name_end = Ext2Format::DirectoryEntryHeaderBytes.checked_add(name_length)?;
        if name_end > record_length || record_length > self.bytes.len() {
            return None;
        }
        self.bytes
            .get(Ext2Format::DirectoryEntryHeaderBytes..name_end)
    }
}

/// A directory entry checked before anything is written (the plan of plan-then-write): its name,
/// record length and position fit one block. `write` then cannot fail.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DirectoryEntryPlan<'name> {
    offset: usize,
    inode: u32,
    record_length: u16,
    name: &'name [u8],
    name_length: u8,
    file_type: u8,
}

impl<'name> DirectoryEntryPlan<'name> {
    /// None unless the name fits `name_len`, 8 + name length <= `record_length`, the offset and
    /// the record length are multiples of four, and the record ends within the block.
    pub fn new(
        offset: usize,
        inode: u32,
        record_length: u16,
        name: &'name [u8],
        file_type: u8,
    ) -> Option<Self> {
        let name_length = u8::try_from(name.len()).ok()?;
        let record_bytes = usize::from(record_length);
        let fits_record =
            Ext2Format::DirectoryEntryHeaderBytes.checked_add(name.len())? <= record_bytes;
        let aligned = offset.is_multiple_of(Ext2Format::DirectoryEntryAlignment)
            && record_bytes.is_multiple_of(Ext2Format::DirectoryEntryAlignment);
        let fits_block = offset.checked_add(record_bytes)? <= ClassicProfile::BlockBytes;
        (fits_record && aligned && fits_block).then_some(Self {
            offset,
            inode,
            record_length,
            name,
            name_length,
            file_type,
        })
    }

    /// Writes the header and the name into `block`. Bytes after the name, up to the record
    /// length, are left as they are (the C++ wrote into a zeroed block).
    pub fn write(&self, block: &mut Ext2Block) {
        if let Some(mut header) =
            StructureViewMut::<DirectoryEntryHeader>::within(block, self.offset)
        {
            header.put(DirectoryEntryHeader::Inode, self.inode);
            header.put(DirectoryEntryHeader::RecordLength, self.record_length);
            header.put(DirectoryEntryHeader::NameLength, self.name_length);
            header.put(DirectoryEntryHeader::FileType, self.file_type);
        }
        let name_start = self
            .offset
            .checked_add(Ext2Format::DirectoryEntryHeaderBytes);
        let name_end = name_start.and_then(|start| start.checked_add(self.name.len()));
        let target = name_start
            .zip(name_end)
            .and_then(|(start, end)| block.get_mut(start..end));
        for (byte, source) in target.unwrap_or_default().iter_mut().zip(self.name) {
            *byte = *source;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A view the test needed could not be made.
    #[derive(Debug)]
    struct MissingView;

    /// Tests return an error rather than panic on a missing view (expect is denied).
    type TestResult = Result<(), MissingView>;

    /// The (offset, width) of every field, in table order.
    fn offsets_and_widths(spans: &[FieldSpan]) -> impl Iterator<Item = (usize, usize)> + '_ {
        spans.iter().map(|span| (span.start, span.end - span.start))
    }

    #[test]
    fn every_field_matches_the_linux_structures() {
        // Written out from the Linux structs ext2_super_block, ext2_group_desc, ext2_inode and
        // ext2_dir_entry_2 (offset, width), as in docs/os-concepts/ext2-on-disk-layout.md.
        let superblock = [
            (0, 4),
            (4, 4),
            (8, 4),
            (12, 4),
            (16, 4),
            (20, 4),
            (24, 4),
            (28, 4),
            (32, 4),
            (36, 4),
            (40, 4),
            (44, 4),
            (48, 4),
            (52, 2),
            (54, 2),
            (56, 2),
            (58, 2),
            (60, 2),
            (62, 2),
            (64, 4),
            (68, 4),
            (72, 4),
            (76, 4),
            (80, 2),
            (82, 2),
            (84, 4),
            (88, 2),
            (90, 2),
            (92, 4),
            (96, 4),
            (100, 4),
            (104, 16),
            (120, 16),
            (206, 2),
        ];
        let group_descriptor = [(0, 4), (4, 4), (8, 4), (12, 2), (14, 2), (16, 2)];
        let inode = [
            (0, 2),
            (4, 4),
            (8, 4),
            (12, 4),
            (16, 4),
            (26, 2),
            (28, 4),
            (40, 4),
        ];
        let directory_entry_header = [(0, 4), (4, 2), (6, 1), (7, 1)];
        assert!(offsets_and_widths(SuperblockSpans).eq(superblock));
        assert!(offsets_and_widths(GroupDescriptorSpans).eq(group_descriptor));
        assert!(offsets_and_widths(InodeSpans).eq(inode));
        assert!(offsets_and_widths(DirectoryEntryHeaderSpans).eq(directory_entry_header));
    }

    #[test]
    fn block_and_identifier_fields_carry_their_types() -> TestResult {
        let mut bytes = [0_u8; 32];
        let mut descriptor =
            StructureViewMut::<GroupDescriptor>::new(&mut bytes).ok_or(MissingView)?;
        descriptor.put(
            GroupDescriptor::InodeTable,
            Ext2BlockNumber::new(0x0a0b_0c0d),
        );
        assert_eq!(
            descriptor.get(GroupDescriptor::InodeTable),
            Ext2BlockNumber::new(0x0a0b_0c0d)
        );
        assert_eq!(&bytes[8..12], &[0x0d, 0x0c, 0x0b, 0x0a]);
        let superblock = [0x5a_u8; 1024];
        let view = StructureView::<Superblock>::new(&superblock).ok_or(MissingView)?;
        assert_eq!(view.get(Superblock::VolumeName), [0x5a; IdentifierBytes]);
        Ok(())
    }

    #[test]
    fn fields_are_placed_where_declared() {
        // At run time, not in a const: the tables above are all evaluated by the compiler.
        let links: Field16<Inode> = Field::at(26);
        assert_eq!((links.span().start, links.span().end), (26, 28));
        assert_eq!(links.range(), 26..28);
    }

    #[test]
    fn every_structure_table_is_sorted_and_fits() {
        assert!(spans_fit(SuperblockSpans, Superblock::Bytes));
        assert!(spans_fit(GroupDescriptorSpans, GroupDescriptor::Bytes));
        assert!(spans_fit(InodeSpans, Inode::Bytes));
        assert!(spans_fit(
            DirectoryEntryHeaderSpans,
            DirectoryEntryHeader::Bytes
        ));
        // The check itself refuses overlap, disorder and a field past the end.
        let overlapping = [
            FieldSpan { start: 0, end: 4 },
            FieldSpan { start: 2, end: 6 },
        ];
        let past_end = [FieldSpan { start: 30, end: 34 }];
        assert!(!spans_fit(&overlapping, 32));
        assert!(!spans_fit(&past_end, 32));
    }

    #[test]
    fn puts_are_little_endian_and_round_trip() -> TestResult {
        let mut bytes = [0_u8; 1024];
        let mut view = StructureViewMut::<Superblock>::new(&mut bytes).ok_or(MissingView)?;
        view.put(Superblock::Magic, Ext2Format::Magic);
        view.put(Superblock::BlocksCount, 0x0102_0304_u32);
        view.put(Superblock::Uuid, [7_u8; IdentifierBytes]);
        assert_eq!(view.get(Superblock::Magic), 0xef53);
        assert_eq!(view.get(Superblock::BlocksCount), 0x0102_0304);
        assert_eq!(&bytes[56..58], &[0x53, 0xef]);
        assert_eq!(&bytes[4..8], &[4, 3, 2, 1]);
        assert_eq!(&bytes[104..120], &[7; 16]);
        Ok(())
    }

    #[test]
    fn low_bit_puts_truncate_like_the_cpp() -> TestResult {
        let mut bytes = [0_u8; 32];
        let mut view = StructureViewMut::<GroupDescriptor>::new(&mut bytes).ok_or(MissingView)?;
        view.put_low_bits_16(GroupDescriptor::FreeBlocksCount, 0x0001_8000);
        assert_eq!(view.get(GroupDescriptor::FreeBlocksCount), 0x8000);
        let mut superblock = [0_u8; 1024];
        let mut view = StructureViewMut::<Superblock>::new(&mut superblock).ok_or(MissingView)?;
        view.put_low_bits_32(Superblock::FreeBlocksCount, 0x1_0000_0005);
        assert_eq!(view.get(Superblock::FreeBlocksCount), 5);
        Ok(())
    }

    #[test]
    fn views_need_exactly_their_structure() {
        let bytes = [0_u8; 200];
        assert!(StructureView::<Inode>::new(&bytes[..127]).is_none());
        assert!(StructureView::<Inode>::new(&bytes[..128]).is_some());
        assert!(StructureView::<Inode>::new(&bytes[..129]).is_none());
        assert!(StructureView::<Inode>::within(&bytes, 72).is_some());
        assert!(StructureView::<Inode>::within(&bytes, 73).is_none());
        assert!(StructureView::<Inode>::within(&bytes, usize::MAX).is_none());
    }

    #[test]
    fn superblock_positions_lie_inside_one_block() -> TestResult {
        let mut block = [0_u8; ClassicProfile::BlockBytes];
        let mut primary = SuperblockPosition::PrimaryAfterBootBlock
            .view_mut(&mut block)
            .ok_or(MissingView)?;
        primary.put(Superblock::Magic, Ext2Format::Magic);
        assert_eq!(&block[1024 + 56..1024 + 58], &[0x53, 0xef]);
        let backup = SuperblockPosition::BackupAtBlockStart
            .view(&block)
            .ok_or(MissingView)?;
        assert_eq!(backup.get(Superblock::Magic), 0);
        Ok(())
    }

    #[test]
    fn inode_numbers_start_at_one() {
        assert_eq!(
            Ext2Format::inode_table_offset(0, ClassicProfile::InodeBytes),
            None
        );
        assert_eq!(
            Ext2Format::inode_table_offset(Ext2Format::RootInode, ClassicProfile::InodeBytes),
            Some(128)
        );
        assert_eq!(
            Ext2Format::inode_table_offset(
                Ext2Format::FirstNonReservedInode,
                ClassicProfile::InodeBytes
            ),
            Some(1280)
        );
        assert_eq!(Ext2Format::inode_table_offset(u32::MAX, usize::MAX), None);
    }

    #[test]
    fn directory_entries_write_and_read_back() -> TestResult {
        let mut block = [0_u8; ClassicProfile::BlockBytes];
        let dot = DirectoryEntryPlan::new(
            0,
            Ext2Format::RootInode,
            12,
            b".",
            Ext2Format::DirectoryFileType,
        )
        .ok_or(MissingView)?;
        let last =
            DirectoryEntryPlan::new(24, 11, 4072, b"lost+found", Ext2Format::DirectoryFileType)
                .ok_or(MissingView)?;
        dot.write(&mut block);
        last.write(&mut block);
        assert_eq!(&block[..12], &[2, 0, 0, 0, 12, 0, 1, 2, b'.', 0, 0, 0]);
        let entry = DirectoryEntryView::new(&block[24..]).ok_or(MissingView)?;
        assert_eq!(entry.name(), Some(&b"lost+found"[..]));
        let header = entry.header().ok_or(MissingView)?;
        assert_eq!(header.get(DirectoryEntryHeader::RecordLength), 4072);
        Ok(())
    }

    #[test]
    fn directory_entry_plans_refuse_what_does_not_fit() {
        let file_type = Ext2Format::DirectoryFileType;
        // The name must fit the record after the header.
        assert!(DirectoryEntryPlan::new(0, 2, 12, b"abcd", file_type).is_some());
        assert!(DirectoryEntryPlan::new(0, 2, 12, b"abcde", file_type).is_none());
        // Offset and record length are multiples of four.
        assert!(DirectoryEntryPlan::new(2, 2, 12, b".", file_type).is_none());
        assert!(DirectoryEntryPlan::new(0, 2, 10, b".", file_type).is_none());
        // The record ends inside the block.
        assert!(DirectoryEntryPlan::new(4084, 2, 12, b".", file_type).is_some());
        assert!(DirectoryEntryPlan::new(4088, 2, 12, b".", file_type).is_none());
        // name_len is one byte.
        let long = [b'a'; 256];
        assert!(DirectoryEntryPlan::new(0, 2, 264, &long, file_type).is_none());
        assert!(DirectoryEntryPlan::new(0, 2, 264, &long[..255], file_type).is_some());
    }

    #[test]
    fn a_read_name_is_bounded_by_its_record_and_the_block() -> TestResult {
        let mut bytes = [0_u8; 16];
        bytes[4] = 12; // record length 12
        bytes[6] = 5; // name length 5: 8 + 5 > 12
        assert_eq!(
            DirectoryEntryView::new(&bytes).ok_or(MissingView)?.name(),
            None
        );
        bytes[6] = 4;
        assert_eq!(
            DirectoryEntryView::new(&bytes).ok_or(MissingView)?.name(),
            Some(&[0_u8; 4][..])
        );
        bytes[4] = 20; // the record runs past the 16 bytes left
        assert_eq!(
            DirectoryEntryView::new(&bytes).ok_or(MissingView)?.name(),
            None
        );
        assert!(DirectoryEntryView::new(&bytes[..7]).is_none());
        Ok(())
    }

    #[test]
    fn admitted_features_are_the_classic_words() {
        assert_eq!(
            ClassicProfile::AdmittedFeatures,
            FeatureWords {
                compatible: 0,
                incompatible: 2,
                read_only_compatible: 3
            }
        );
    }
}
