//! Volume label/root-directory recognition and bounded media-name generation.
#![forbid(unsafe_code)]

use super::VolumeProbe::{FatDirectoryEntryBytes, VolumeLabelBytes, same};
use brook_shared::utilities::byte_order::ByteOrder::read_u32_le;

const PrintableMinimum: u8 = 0x20;
const PrintableMaximum: u8 = 0x7e;
pub const VolumeFatNameBytes: usize = 11;
pub const VolumeSuffixMaximumBytes: usize = 3;
const DecimalRadix: u32 = 10;
const UniqueOneDigitSuffixBytes: u32 = 2;
const UniqueTwoDigitSuffixBytes: u32 = 3;
const FatAttributesOffset: usize = 11;
const FatEndOfDirectory: u8 = 0;
const FatDeletedEntry: u8 = 0xe5;
const FatLongNameMask: u8 = 0x3f;
const FatLongNameAttribute: u8 = 0x0f;
const FatVolumeLabelAttribute: u8 = 0x08;
const FatLabelAttributeMask: u8 = 0x18;
const MediaNameMaximum: usize = 40;
const MediaNameMinimumCapacity: usize = 2; // one character plus the NUL
pub const UniqueFirstSuffix: u32 = 2;
pub const UniqueSuffixLimit: u32 = 100;
// The C++ folds case by subtracting this from any byte, so R also matches the 2 in E2B.
// Kept as is: the match only makes a stick read-only.
const AsciiCaseOffset: u8 = b'a' - b'A';
const GptEntryCountOffset: usize = 80;
const GptEntrySizeOffset: usize = 84;
const GptEntryMinimum: u32 = 128;
const GptEntryMaximum: u32 = 4096;
const GptEntryAlignment: u32 = 8;

// Microsoft GPT partition types, in the C++ order: basic data (also BitLocker), reserved,
// recovery, LDM metadata, LDM data, Storage Spaces.
const MicrosoftTypes: [[u8; 16]; 6] = [
    // basic data
    [
        0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99,
        0xc7,
    ],
    // reserved
    [
        0x16, 0xe3, 0xc9, 0xe3, 0x5c, 0x0b, 0xb8, 0x4d, 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15,
        0xae,
    ],
    // recovery
    [
        0xa4, 0xbb, 0x94, 0xde, 0xd1, 0x06, 0x40, 0x4d, 0xa1, 0x6a, 0xbf, 0xd5, 0x01, 0x79, 0xd6,
        0xac,
    ],
    // LDM metadata
    [
        0xaa, 0xc8, 0x08, 0x58, 0x8f, 0x7e, 0xe0, 0x42, 0x85, 0xd2, 0xe1, 0xe9, 0x04, 0x34, 0xcf,
        0xb3,
    ],
    // LDM data
    [
        0xa0, 0x60, 0x9b, 0xaf, 0x31, 0x14, 0x62, 0x4f, 0xbc, 0x68, 0x33, 0x11, 0x71, 0x4a, 0x69,
        0xad,
    ],
    // Storage Spaces
    [
        0x8f, 0xaf, 0x5c, 0xe7, 0x80, 0xf6, 0xee, 0x4c, 0xaf, 0xa3, 0xb0, 0x01, 0xe5, 0x6e, 0xfc,
        0x2d,
    ],
];

/// Preserve the copied suffix after the terminator exactly when trailing padding was removed.
/// Return the number of bytes touched and whether the resulting label is nonempty.
pub fn copy_label(output: &mut [u8], input: &[u8]) -> (usize, bool) {
    if output.is_empty() {
        return (0, false);
    }
    let mut used = 0;
    for &byte in input.iter().take(output.len() - 1) {
        if byte == 0 {
            break;
        }
        output[used] = if !(PrintableMinimum..=PrintableMaximum).contains(&byte) {
            b'_'
        } else {
            byte
        };
        used += 1;
    }
    let copied = used;
    while used != 0 && output[used - 1] == b' ' {
        used -= 1;
    }
    output[used] = 0;
    (copied.max(used + 1), used != 0)
}

pub fn fat_root_has(directory: &[u8], name: &[u8; VolumeFatNameBytes]) -> bool {
    for entry in directory.chunks_exact(FatDirectoryEntryBytes) {
        if entry[0] == FatEndOfDirectory {
            return false;
        }
        if entry[0] == FatDeletedEntry
            || entry[FatAttributesOffset] & FatLongNameMask == FatLongNameAttribute
            || entry[FatAttributesOffset] & FatVolumeLabelAttribute != 0
        {
            continue;
        }
        if same(entry, 0, name) {
            return true;
        }
    }
    false
}

pub fn fat_root_is_brook_boot(directory: &[u8]) -> bool {
    fat_root_has(directory, b"BROOK   CFG") || fat_root_has(directory, b"KERNEL     ")
}

pub fn fat_root_is_multiboot(directory: &[u8]) -> bool {
    [
        b"_ISO       ",
        b"VENTOY     ",
        b"MULTIBOOT  ",
        b"GRLDR      ",
    ]
    .iter()
    .any(|name| fat_root_has(directory, name))
}

pub fn label_is_multiboot(label: &[u8]) -> bool {
    const Names: [&[u8]; 4] = [b"VENTOY", b"VTOYEFI", b"E2B", b"MULTIBOOT"];
    Names.iter().any(|name| {
        label.len() == name.len()
            && label.iter().zip(name.iter()).all(|(&byte, &marker)| {
                byte == marker || byte.wrapping_sub(AsciiCaseOffset) == marker
            })
    })
}

pub fn gpt_has_microsoft_type(header: &[u8], entries: &[u8]) -> bool {
    if !same(header, 0, b"EFI PART") {
        return false;
    }
    let Some(count) = read_u32_le(header, GptEntryCountOffset) else {
        return false;
    };
    let Some(size) = read_u32_le(header, GptEntrySizeOffset) else {
        return false;
    };
    if !(GptEntryMinimum..=GptEntryMaximum).contains(&size) || size % GptEntryAlignment != 0 {
        return false;
    }
    entries
        .chunks_exact(size as usize)
        .take(count as usize)
        .any(|entry| MicrosoftTypes.iter().any(|kind| same(entry, 0, kind)))
}

/// Small value returned to the C++ owner of a label/name buffer. Only the prefix is written.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VolumeTextOutcome {
    pub bytes: [u8; VolumeLabelBytes],
    pub written: u32,
    pub succeeded: bool,
}
impl Default for VolumeTextOutcome {
    fn default() -> Self {
        Self {
            bytes: [0; VolumeLabelBytes],
            written: 0,
            succeeded: false,
        }
    }
}

pub fn fat_root_label(directory: &[u8], capacity: usize) -> VolumeTextOutcome {
    let mut result = VolumeTextOutcome::default();
    for entry in directory.chunks_exact(FatDirectoryEntryBytes) {
        if entry[0] == FatEndOfDirectory {
            return result;
        }
        if entry[0] == FatDeletedEntry
            || entry[FatAttributesOffset] & FatLongNameMask == FatLongNameAttribute
        {
            continue;
        }
        if entry[FatAttributesOffset] & FatLabelAttributeMask == FatVolumeLabelAttribute {
            let limit = capacity.min(result.bytes.len());
            let (written, nonempty) =
                copy_label(&mut result.bytes[..limit], &entry[..VolumeFatNameBytes]);
            result.written = written as u32;
            result.succeeded = nonempty;
            return result;
        }
    }
    result
}

pub fn media_name(label: &[u8], fallback: &[u8], capacity: usize) -> VolumeTextOutcome {
    let mut result = VolumeTextOutcome::default();
    if capacity < MediaNameMinimumCapacity {
        return result;
    }
    let limit = (capacity - 1).min(MediaNameMaximum);
    let mut used = 0;
    let mut copied = 0;
    for source in [label, fallback] {
        if used != 0 {
            break;
        }
        for &byte in source {
            if byte == 0 || used == limit {
                break;
            }
            let mut mapped = if !(PrintableMinimum..=PrintableMaximum).contains(&byte)
                || matches!(byte, b'/' | b'\\')
            {
                b'_'
            } else {
                byte
            };
            if used == 0 && mapped == b'.' {
                mapped = b'_';
            }
            if used == 0 && mapped == b' ' {
                continue;
            }
            result.bytes[used] = mapped;
            used += 1;
        }
        copied = copied.max(used);
        while used != 0 && result.bytes[used - 1] == b' ' {
            used -= 1;
        }
    }
    if used == 0 {
        result.bytes[0] = b'_';
        used = 1;
    }
    result.bytes[used] = 0;
    result.written = copied.max(used + 1) as u32;
    result.succeeded = true;
    result
}

/// C++ owns its Taken callback. Each candidate suffix and its placement cross by value.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VolumeSuffixOutcome {
    pub at: u32,
    pub bytes: [u8; VolumeSuffixMaximumBytes],
    pub length: u8,
    pub succeeded: bool,
}
pub fn unique_suffix(base: u32, capacity: u32, number: u32) -> VolumeSuffixOutcome {
    if !(UniqueFirstSuffix..UniqueSuffixLimit).contains(&number) || base >= capacity {
        return VolumeSuffixOutcome::default();
    }
    let mut bytes = [b'-', 0, 0];
    let length = if number >= DecimalRadix {
        bytes[1] = b'0' + (number / DecimalRadix) as u8;
        bytes[2] = b'0' + (number % DecimalRadix) as u8;
        UniqueTwoDigitSuffixBytes
    } else {
        bytes[1] = b'0' + number as u8;
        UniqueOneDigitSuffixBytes
    };
    let Some(last_start) = capacity.checked_sub(length + 1) else {
        return VolumeSuffixOutcome::default();
    };
    VolumeSuffixOutcome {
        at: base.min(last_start),
        bytes,
        length: length as u8,
        succeeded: true,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn multiboot_label_match_folds_case_and_the_ascii_case_offset() {
        // The C++ accepts a byte 32 above its marker, so R matches the 2 in E2B.
        assert!(label_is_multiboot(b"ERB"));
        assert!(!label_is_multiboot(b"E3B"));
    }

    #[test]
    fn fixed_labels_names_and_suffixes_preserve_bytes() {
        let mut label = [0x5a; 12];
        assert_eq!(copy_label(&mut label, b"A\xff  "), (4, true));
        assert_eq!(&label[..5], b"A_\0 Z");
        let name = media_name(b"  .foo/  ", b"fallback", 48);
        assert_eq!(&name.bytes[..8], b"_foo_\0 \0");
        assert_eq!(name.written, 7);
        assert_eq!(&media_name(b" ", b"usb", 48).bytes[..4], b"usb\0");
        assert!(!media_name(b"x", b"y", 1).succeeded);
        assert_eq!(
            unique_suffix(7, 8, 2),
            VolumeSuffixOutcome {
                at: 5,
                bytes: [b'-', b'2', 0],
                length: 2,
                succeeded: true
            }
        );
        assert!(!unique_suffix(1, 2, 99).succeeded);
    }
    #[test]
    fn root_directory_and_gpt_classification() {
        let mut directory = [0; FatDirectoryEntryBytes * 2];
        directory[..VolumeFatNameBytes].copy_from_slice(b"ROOT LABEL ");
        directory[FatAttributesOffset] = FatVolumeLabelAttribute;
        directory[FatDirectoryEntryBytes..FatDirectoryEntryBytes + VolumeFatNameBytes]
            .copy_from_slice(b"BROOK   CFG");
        assert!(fat_root_is_brook_boot(&directory));
        assert!(!fat_root_is_multiboot(&directory));
        let label = fat_root_label(&directory, VolumeLabelBytes);
        assert!(label.succeeded);
        assert_eq!(&label.bytes[..11], b"ROOT LABEL\0");
        assert!(label_is_multiboot(b"Ventoy"));
        assert!(!label_is_multiboot(b"Ventoy2"));
        let mut header = [0; 88];
        header[..8].copy_from_slice(b"EFI PART");
        header[GptEntryCountOffset] = 1;
        header[GptEntrySizeOffset] = 128;
        let mut entries = [0; 128];
        entries[..16].copy_from_slice(&MicrosoftTypes[0]);
        assert!(gpt_has_microsoft_type(&header, &entries));
        assert!(!gpt_has_microsoft_type(&header, &entries[..127]));
    }
}
