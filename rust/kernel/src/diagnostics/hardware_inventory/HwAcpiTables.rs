//! The two ACPI tables the hardware inventory reads: MCFG (where PCI Express configuration space is
//! mapped) and DMAR (the Intel IOMMU's remapping units). Both are parsed from a copy the caller
//! lends; nothing else in an ACPI table is examined.
//! Concept: docs/os-concepts/pci-configuration-space.md.
//! Ported from src/kernel/src/hw_inventory_format.h (task #52).
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

use super::HwText::HwText;

// ---- little-endian reads ----

const ByteBits: u32 = 8;

/// Little-endian value of the first `count` bytes at `offset`; a byte past the end of `table`, or
/// past the eighth, reads as zero (callers have checked the range, so that case never arises).
fn le_at(table: &[u8], offset: usize, count: usize) -> u64 {
    (0..count).fold(0u64, |value, index| {
        let byte = offset
            .checked_add(index)
            .and_then(|at| table.get(at))
            .copied()
            .unwrap_or(0);
        let shift = u32::try_from(index)
            .ok()
            .and_then(|i| i.checked_mul(ByteBits));
        value
            | shift
                .and_then(|bits| u64::from(byte).checked_shl(bits))
                .unwrap_or(0)
    })
}

/// The byte at `offset`, zero past the end (see `le_at`).
fn byte_at(table: &[u8], offset: usize) -> u8 {
    table.get(offset).copied().unwrap_or(0)
}

/// Little-endian value of all of `bytes` (`HwLe`); bytes past the eighth cannot contribute (the C++
/// shifted them out of range, undefined).
pub fn hw_le(bytes: &[u8]) -> u64 {
    le_at(bytes, 0, bytes.len())
}

// ---- MCFG ----

/// Bytes of the MCFG header (ACPI header and reserved): the allocation entries follow.
const McfgHeaderBytes: usize = 44;
/// Bytes of one allocation entry as ACPI lays it out.
const McfgEntryBytes: usize = 16;
const McfgBaseOffset: usize = 0;
const McfgBaseBytes: usize = 8;
const McfgSegmentOffset: usize = 8;
const McfgSegmentBytes: usize = 2;
const McfgStartBusOffset: usize = 10;
const McfgEndBusOffset: usize = 11;

/// One PCI Express configuration-space allocation: segment and bus range at a physical base.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct McfgEntry {
    pub base: u64,
    pub segment: u16,
    pub start_bus: u8,
    pub end_bus: u8,
}

/// The entries of `table`, at most `capacity`, skipping any whose end bus is below its start bus.
/// An absent table or one shorter than the header has none. Pure; nothing is written anywhere.
pub fn parse_mcfg(table: Option<&[u8]>, capacity: usize) -> McfgEntries<'_> {
    let table = table.filter(|bytes| bytes.len() >= McfgHeaderBytes);
    McfgEntries {
        table: table.unwrap_or(&[]),
        offset: McfgHeaderBytes,
        remaining: capacity,
    }
}

/// Iterator over the valid allocation entries of an MCFG table.
#[derive(Clone, Debug)]
pub struct McfgEntries<'table> {
    table: &'table [u8],
    offset: usize,
    remaining: usize,
}

impl Iterator for McfgEntries<'_> {
    type Item = McfgEntry;

    fn next(&mut self) -> Option<McfgEntry> {
        while self.remaining > 0 && self.offset + McfgEntryBytes <= self.table.len() {
            let at = self.offset;
            self.offset += McfgEntryBytes;
            let entry = McfgEntry {
                base: le_at(self.table, at + McfgBaseOffset, McfgBaseBytes),
                segment: u16::try_from(le_at(self.table, at + McfgSegmentOffset, McfgSegmentBytes))
                    .unwrap_or(0),
                start_bus: byte_at(self.table, at + McfgStartBusOffset),
                end_bus: byte_at(self.table, at + McfgEndBusOffset),
            };
            if entry.end_bus < entry.start_bus {
                continue;
            }
            self.remaining -= 1;
            return Some(entry);
        }
        None
    }
}

/// An output array of whole MCFG entries in the C++ layout of `HwMcfgEntry`: base at 0, segment at
/// 8, start bus at 10, end bus at 11, 16 bytes each (the facade pins the layout with static_asserts).
/// Checked to be a whole number of entries before anything is written; the padding bytes are never
/// written.
#[derive(Debug)]
pub struct McfgOutput<'call> {
    bytes: &'call mut [MaybeUninit<u8>],
}

/// The output is not a whole number of entries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum McfgOutputError {
    NotWholeEntries,
}

/// Size of one entry in the output array, the C++ `sizeof(HwMcfgEntry)`.
pub const McfgOutputEntryBytes: usize = 16;

impl<'call> McfgOutput<'call> {
    pub fn new(bytes: &'call mut [MaybeUninit<u8>]) -> Result<Self, McfgOutputError> {
        if !bytes.len().is_multiple_of(McfgOutputEntryBytes) {
            return Err(McfgOutputError::NotWholeEntries);
        }
        Ok(Self { bytes })
    }

    /// How many entries fit.
    pub fn capacity(&self) -> usize {
        self.bytes.len() / McfgOutputEntryBytes
    }

    /// Writes `entries` from the start of the output and returns how many it wrote. Cannot fail:
    /// the plan (`parse_mcfg` with this output's capacity) already limited the count.
    pub fn write(self, entries: McfgEntries<'_>) -> u32 {
        let mut written = 0u32;
        for (slot, entry) in self
            .bytes
            .chunks_exact_mut(McfgOutputEntryBytes)
            .zip(entries)
        {
            put(slot, McfgBaseOffset, &entry.base.to_le_bytes());
            put(slot, McfgSegmentOffset, &entry.segment.to_le_bytes());
            put(slot, McfgStartBusOffset, &[entry.start_bus]);
            put(slot, McfgEndBusOffset, &[entry.end_bus]);
            written += 1;
        }
        written
    }
}

/// Writes `values` into `slot` at `offset`.
fn put(slot: &mut [MaybeUninit<u8>], offset: usize, values: &[u8]) {
    for (index, &value) in values.iter().enumerate() {
        if let Some(byte) = slot.get_mut(offset + index) {
            byte.write(value);
        }
    }
}

// ---- DMAR ----

const DmarHeaderBytes: usize = 48;
const DmarHostAddressWidthOffset: usize = 36;
const DmarFlagsOffset: usize = 37;
const DmarInterruptRemapping: u8 = 1;
const DmarX2ApicOptOut: u8 = 2;
const DmarDmaControlOptIn: u8 = 4;
/// Every remapping structure starts with a type (2 bytes) and a length (2 bytes).
const StructureHeaderBytes: usize = 4;
const StructureTypeBytes: usize = 2;
const StructureLengthOffset: usize = 2;
const StructureFlagsOffset: usize = 4;
const StructureSegmentOffset: usize = 6;
const StructureBaseOffset: usize = 8;
const WordBytes: usize = 2;
const DoubleWordBytes: usize = 4;
const QuadWordBytes: usize = 8;
/// DRHD: type, length, flags, size, segment, register base, then device scopes.
const DrhdBytes: usize = 16;
const DrhdIncludePciAll: u8 = 1;
/// RMRR: reserved region base and limit, then scopes.
const RmrrBytes: usize = 24;
const RmrrLimitOffset: usize = 16;
/// ATSR: flags, segment, then scopes.
const AtsrBytes: usize = 8;
/// RHSA: register base and proximity domain.
const RhsaBytes: usize = 20;
const RhsaProximityOffset: usize = 16;
/// ANDD: device number and the ACPI namespace name.
const AnddBytes: usize = 8;
const AnddDeviceOffset: usize = 7;
const AnddNameLimit: usize = 32;
/// Structure types.
const TypeDrhd: u64 = 0;
const TypeRmrr: u64 = 1;
const TypeAtsr: u64 = 2;
const TypeRhsa: u64 = 3;
const TypeAndd: u64 = 4;

/// A device scope entry: type, length, reserved, enumeration id, start bus, then (device, function)
/// path pairs.
const ScopeHeaderBytes: usize = 6;
const ScopeLengthOffset: usize = 1;
const ScopeIdOffset: usize = 4;
const ScopeBusOffset: usize = 5;
const PathPairBytes: usize = 2;
const ScopeEndpoint: u8 = 1;
const ScopeBridge: u8 = 2;
const ScopeIoApic: u8 = 3;
const ScopeHpet: u8 = 4;
const ScopeAcpiNamespace: u8 = 5;
const HexTwoDigits: u32 = 2;
const HexOneDigit: u32 = 1;
const HexEightDigits: u32 = 8;

/// The name of a scope's device type.
fn scope_name(kind: u8) -> &'static [u8] {
    match kind {
        ScopeEndpoint => b"endpoint",
        ScopeBridge => b"bridge",
        ScopeIoApic => b"ioapic",
        ScopeHpet => b"hpet",
        ScopeAcpiNamespace => b"acpi-ns",
        _ => b"type?",
    }
}

/// Appends the device scopes in `scopes` (the bytes after a structure's fixed part), stopping at the
/// first scope that is short or runs past the end.
fn format_dmar_scopes(text: &mut HwText<'_>, scopes: &[u8]) {
    let mut offset = 0usize;
    while offset + ScopeHeaderBytes <= scopes.len() {
        let kind = byte_at(scopes, offset);
        let length = usize::from(byte_at(scopes, offset + ScopeLengthOffset));
        if length < ScopeHeaderBytes || offset + length > scopes.len() {
            break;
        }
        text.string(b" scope:");
        text.string(scope_name(kind));
        text.ch(b'(');
        text.string(b"id ");
        text.dec(u64::from(byte_at(scopes, offset + ScopeIdOffset)));
        text.string(b" bus ");
        text.hex(
            u64::from(byte_at(scopes, offset + ScopeBusOffset)),
            HexTwoDigits,
        );
        let mut path = offset + ScopeHeaderBytes;
        while path + PathPairBytes <= offset + length {
            text.string(b" path ");
            text.hex(u64::from(byte_at(scopes, path)), HexTwoDigits);
            text.ch(b'.');
            text.hex(u64::from(byte_at(scopes, path + 1)), HexOneDigit);
            path += PathPairBytes;
        }
        text.ch(b')');
        offset += length;
    }
}

/// The bytes of a structure after its fixed part (`fixed` bytes).
fn after_fixed(structure: &[u8], fixed: usize) -> &[u8] {
    structure.get(fixed..).unwrap_or(&[])
}

/// Appends the DMAR summary: the header line, then one line per remapping structure. An absent
/// table or one shorter than the header says so; a structure with a bad length stops the walk.
pub fn format_dmar(text: &mut HwText<'_>, table: Option<&[u8]>) {
    let Some(table) = table.filter(|bytes| bytes.len() >= DmarHeaderBytes) else {
        text.string(b"dmar absent\n");
        return;
    };
    let flags = byte_at(table, DmarFlagsOffset);
    text.string(b"dmar len ");
    text.dec(u64::try_from(table.len()).unwrap_or(u64::MAX));
    text.string(b" host_addr_width ");
    text.dec(u64::from(byte_at(table, DmarHostAddressWidthOffset)) + 1);
    text.string(b" flags ");
    text.hx(u64::from(flags), HexTwoDigits);
    if flags & DmarInterruptRemapping != 0 {
        text.string(b" intr_remap");
    }
    if flags & DmarX2ApicOptOut != 0 {
        text.string(b" x2apic_opt_out");
    }
    if flags & DmarDmaControlOptIn != 0 {
        text.string(b" dma_ctrl_opt_in");
    }
    text.end();
    let mut offset = DmarHeaderBytes;
    while offset + StructureHeaderBytes <= table.len() {
        let kind = le_at(table, offset, StructureTypeBytes);
        let length = usize::try_from(le_at(table, offset + StructureLengthOffset, WordBytes))
            .unwrap_or(usize::MAX);
        if length < StructureHeaderBytes || offset + length > table.len() {
            text.string(b"dmar malformed at ");
            text.dec(u64::try_from(offset).unwrap_or(u64::MAX));
            text.end();
            break;
        }
        let structure = table.get(offset..offset + length).unwrap_or(&[]);
        format_structure(text, kind, structure);
        text.end();
        offset += length;
    }
}

/// One remapping structure's line (without its newline); `structure` is exactly its bytes.
fn format_structure(text: &mut HwText<'_>, kind: u64, structure: &[u8]) {
    let length = structure.len();
    let segment = le_at(structure, StructureSegmentOffset, WordBytes);
    if kind == TypeDrhd && length >= DrhdBytes {
        let flags = byte_at(structure, StructureFlagsOffset);
        text.string(b"dmar drhd flags ");
        text.hx(u64::from(flags), HexTwoDigits);
        if flags & DrhdIncludePciAll != 0 {
            text.string(b" include_pci_all");
        }
        text.string(b" segment ");
        text.dec(segment);
        text.string(b" base ");
        text.hx(
            le_at(structure, StructureBaseOffset, QuadWordBytes),
            HexEightDigits,
        );
        format_dmar_scopes(text, after_fixed(structure, DrhdBytes));
    } else if kind == TypeRmrr && length >= RmrrBytes {
        text.string(b"dmar rmrr segment ");
        text.dec(segment);
        text.string(b" range ");
        text.hx(
            le_at(structure, StructureBaseOffset, QuadWordBytes),
            HexEightDigits,
        );
        text.ch(b'-');
        text.hx(
            le_at(structure, RmrrLimitOffset, QuadWordBytes),
            HexEightDigits,
        );
        format_dmar_scopes(text, after_fixed(structure, RmrrBytes));
    } else if kind == TypeAtsr && length >= AtsrBytes {
        text.string(b"dmar atsr flags ");
        text.hx(
            u64::from(byte_at(structure, StructureFlagsOffset)),
            HexTwoDigits,
        );
        text.string(b" segment ");
        text.dec(segment);
        format_dmar_scopes(text, after_fixed(structure, AtsrBytes));
    } else if kind == TypeRhsa && length >= RhsaBytes {
        text.string(b"dmar rhsa base ");
        text.hx(
            le_at(structure, StructureBaseOffset, QuadWordBytes),
            HexEightDigits,
        );
        text.string(b" proximity ");
        text.dec(le_at(structure, RhsaProximityOffset, DoubleWordBytes));
    } else if kind == TypeAndd && length >= AnddBytes {
        text.string(b"dmar andd device ");
        text.dec(u64::from(byte_at(structure, AnddDeviceOffset)));
        text.string(b" name ");
        let name = after_fixed(structure, AnddBytes);
        text.raw(name.get(..AnddNameLimit).unwrap_or(name));
    } else {
        text.string(b"dmar type ");
        text.dec(kind);
        text.string(b" len ");
        text.dec(u64::try_from(length).unwrap_or(u64::MAX));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    /// Length of the text the C++ `HwFormatDmar` writes for `full_dmar`.
    const ExpectedFullLength: usize = 669;

    fn mcfg(entries: &[(u64, u16, u8, u8)]) -> Vec<u8> {
        let mut table = vec![0u8; McfgHeaderBytes];
        for &(base, segment, start, end) in entries {
            table.extend_from_slice(&base.to_le_bytes());
            table.extend_from_slice(&segment.to_le_bytes());
            table.extend_from_slice(&[start, end, 0, 0, 0, 0]);
        }
        table
    }

    #[test]
    fn hw_le_reads_little_endian() {
        assert_eq!(hw_le(&[]), 0);
        assert_eq!(hw_le(&[0x34, 0x12]), 0x1234);
        assert_eq!(hw_le(&[1, 2, 3, 4, 5, 6, 7, 8]), 0x0807_0605_0403_0201);
        assert_eq!(hw_le(&[1, 0, 0, 0, 0, 0, 0, 0, 0xff]), 1);
    }

    #[test]
    fn mcfg_skips_inverted_bus_ranges_and_honours_capacity() {
        let table = mcfg(&[
            (0xe000_0000, 0, 0, 0x0f),
            (0xf000_0000, 1, 0x20, 0x10),
            (0xf100_0000, 2, 0, 0xff),
        ]);
        let all: Vec<McfgEntry> = parse_mcfg(Some(&table), 8).collect();
        assert_eq!(all.len(), 2);
        assert_eq!(all.first().map(|e| e.base), Some(0xe000_0000));
        assert_eq!(all.get(1).map(|e| (e.segment, e.end_bus)), Some((2, 0xff)));
        assert_eq!(parse_mcfg(Some(&table), 1).count(), 1);
        assert_eq!(parse_mcfg(Some(&table), 0).count(), 0);
        assert_eq!(parse_mcfg(None, 8).count(), 0);
        assert_eq!(
            parse_mcfg(Some(&table[..McfgHeaderBytes - 1]), 8).count(),
            0
        );
        // A partial last entry is not read.
        assert_eq!(
            parse_mcfg(Some(&table[..McfgHeaderBytes + McfgEntryBytes - 1]), 8).count(),
            0
        );
    }

    #[test]
    fn mcfg_output_must_be_whole_entries() {
        for length in [1usize, 15, 17, 33] {
            let mut storage = vec![MaybeUninit::<u8>::uninit(); length];
            assert_eq!(
                McfgOutput::new(&mut storage).map(|_| ()),
                Err(McfgOutputError::NotWholeEntries)
            );
        }
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 32];
        let Ok(output) = McfgOutput::new(&mut storage) else {
            unreachable!("two whole entries");
        };
        assert_eq!(output.capacity(), 2);
        let table = mcfg(&[(1, 2, 3, 4)]);
        assert_eq!(output.write(parse_mcfg(Some(&table), 2)), 1);
    }

    /// Length of the text the formatter produced. Safe tests cannot read MaybeUninit back; the
    /// bytes are compared by parity_hw_inventory_tables against the C++.
    fn dmar_text(table: Option<&[u8]>) -> Vec<u8> {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 4096];
        let mut text = HwText::begin(&mut storage);
        format_dmar(&mut text, table);
        vec![0u8; usize::try_from(text.length()).unwrap_or(0)]
    }

    #[test]
    fn dmar_absent_and_short_tables() {
        assert_eq!(dmar_text(None).len(), "dmar absent\n".len());
        assert_eq!(dmar_text(Some(&[0u8; 47])).len(), "dmar absent\n".len());
    }

    #[test]
    fn dmar_header_line_and_malformed_structure() {
        let mut table = vec![0u8; DmarHeaderBytes];
        table[DmarHostAddressWidthOffset] = 38;
        table[DmarFlagsOffset] = 0x03;
        // "dmar len 48 host_addr_width 39 flags 0x03 intr_remap x2apic_opt_out\n" is 68 bytes
        assert_eq!(dmar_text(Some(&table)).len(), 68);
        table.extend_from_slice(&[0, 0, 3, 0]);
        // A structure shorter than its own header: "dmar malformed at 48\n" follows.
        assert_eq!(
            dmar_text(Some(&table)).len(),
            68 + "dmar malformed at 48\n".len()
        );
    }

    /// The corpus's all-structure DMAR body (hw_inventory_tables): two DRHDs, an RMRR, two ATSRs, an RHSA,
    /// an ANDD with unprintable name bytes, an unknown type and a DRHD with three scopes.
    fn full_dmar() -> Vec<u8> {
        let mut table = vec![0u8; DmarHeaderBytes];
        table[DmarHostAddressWidthOffset] = 38;
        table[DmarFlagsOffset] = 0x07;
        let body: [&[u8]; 9] = [
            &[
                0, 0, 24, 0, 0, 0, 0, 0, 0x00, 0x00, 0xd9, 0xfe, 0, 0, 0, 0, 1, 8, 0, 0, 0, 0, 2, 0,
            ],
            &[0, 0, 16, 0, 1, 0, 0, 0, 0x00, 0x10, 0xd9, 0xfe, 0, 0, 0, 0],
            &[
                1, 0, 32, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0, 0, 0xff, 0xff, 0x9f, 0x3e, 0,
                0, 0, 0, 1, 8, 0, 0, 0, 0, 0x14, 0,
            ],
            &[2, 0, 8, 0, 1, 0, 3, 0],
            &[
                2, 0, 20, 0, 1, 0, 3, 0, 2, 12, 0, 0, 5, 7, 0x1c, 3, 0x1d, 4, 0, 0,
            ],
            &[
                3, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0xd9, 0xfe, 0, 0, 0, 0, 7, 0, 0, 0,
            ],
            &[
                4, 0, 16, 0, 0, 0, 0, 5, b'A', b'C', b'P', b'I', 1, b'x', 0xff, b'z',
            ],
            &[5, 0, 12, 0, 0, 0, 0, 0, 1, 2, 3, 4],
            &[
                0, 0, 40, 0, 0, 0, 0, 0, 0, 0, 0xda, 0xfe, 0, 0, 0, 0, 3, 8, 0, 0, 1, 0, 0x1f, 7,
                4, 8, 0, 0, 2, 0, 0x1e, 6, 9, 6, 0, 0, 0, 0, 0, 0,
            ],
        ];
        for structure in body {
            table.extend_from_slice(structure);
        }
        table
    }

    #[test]
    fn every_structure_type_has_its_line() {
        // The text the C++ writes for this table is 669 bytes (the C++ original's, printed once); the walk visits all
        // nine structures and the scopes of four of them.
        assert_eq!(dmar_text(Some(&full_dmar())).len(), ExpectedFullLength);
    }

    #[test]
    fn scope_walk_stops_at_a_short_or_overrunning_scope() {
        let mut table = vec![0u8; DmarHeaderBytes];
        // A DRHD whose only scope claims 200 bytes: the line is printed without a scope.
        table.extend_from_slice(&[
            0, 0, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 200, 0, 0, 0, 0, 2, 0,
        ]);
        let with_bad_scope = dmar_text(Some(&table)).len();
        table.truncate(DmarHeaderBytes);
        table.extend_from_slice(&[0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
        assert_eq!(with_bad_scope, dmar_text(Some(&table)).len());
    }

    #[test]
    fn a_namespace_device_name_is_cut_at_its_limit() {
        let with_name = |bytes: u8| {
            let mut table = vec![0u8; DmarHeaderBytes];
            table.extend_from_slice(&[4, 0, 8 + bytes, 0, 0, 0, 0, 5]);
            table.resize(table.len() + usize::from(bytes), b'A');
            dmar_text(Some(&table)).len()
        };
        let limit = AnddNameLimit as u8;
        assert_eq!(limit, 32);
        assert_eq!(with_name(limit - 1) + 1, with_name(limit));
        assert_eq!(with_name(limit + 1), with_name(limit));
    }
}
