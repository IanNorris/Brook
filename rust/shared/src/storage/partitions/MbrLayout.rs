//! Shared on-disk primary partition table layout, used by the GPT protective classifier and
//! the primary-data partition parser. They deliberately apply different admission rules.
#![forbid(unsafe_code)]

use crate::units::ByteCount::SectorSize;

pub const MbrSectorBytes: usize = SectorSize.get() as usize;
pub const MbrEntriesOffset: usize = 446;
pub const MbrEntryBytes: usize = 16;
pub const MbrEntryCount: usize = 4;
pub const MbrBootFlagOffset: usize = 0;
pub const MbrTypeOffset: usize = 4;
pub const MbrFirstSectorOffset: usize = 8;
pub const MbrSectorCountOffset: usize = 12;
pub const MbrUnusedType: u8 = 0;
pub const MbrProtectiveType: u8 = 0xee;

const MbrSignatureOffsets: [(usize, u8); 2] = [(510, 0x55), (511, 0xaa)];

pub fn has_signature(sector: &[u8]) -> bool {
    MbrSignatureOffsets
        .iter()
        .all(|&(offset, expected)| sector.get(offset) == Some(&expected))
}
