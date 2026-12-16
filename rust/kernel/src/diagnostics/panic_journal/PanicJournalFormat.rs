//! The panic journal's slot rule and its fixed-width little-endian fields.
//! Concepts: docs/os-concepts/crash-surviving-records.md.
//! Ported from src/kernel/src/panic_journal.h (PanicJournalWritable, PanicJournalPut32/64,
//! PanicJournalGet32/64; task #119).
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

/// Bytes of a 32-bit field.
pub const Word32Bytes: usize = 4;
/// Bytes of a 64-bit field.
pub const Word64Bytes: usize = 8;

/// What inspecting one of the journal's two slots found. The journal's own byte count and checksum
/// play no part in the rule below, so they are not here.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SlotSummary {
    /// A header with the right magic and checksum, whose payload checksum matches.
    pub valid: bool,
    /// Every byte of the header sector is zero.
    pub blank: bool,
    /// The magic and version are right, though the header or payload may not be.
    pub recognized: bool,
    /// The write counter of a valid slot; the newer slot has the larger one.
    pub sequence: u64,
}

/// Whether the journal may be written, given what both slots hold.
///
/// An interrupted first publication can leave one recognizable but invalid slot. That slot is
/// preserved, and only the still blank one is admitted; arbitrary nonzero contents never authorize a
/// write. Two valid slots with the same sequence are ambiguous and refuse.
pub fn journal_writable(first: &SlotSummary, second: &SlotSummary) -> bool {
    if first.valid && second.valid && first.sequence == second.sequence {
        return false;
    }
    first.valid
        || second.valid
        || (first.blank && second.blank)
        || (first.blank && second.recognized)
        || (second.blank && first.recognized)
}

/// The caller's buffer is not exactly the width of the field; nothing was written.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FieldOutputError {
    WrongWidth,
}

/// An output buffer checked to be exactly `WIDTH` bytes. Its bytes may be uninitialized
/// (`ForeignBoundary::output_bytes`), so nothing here reads them.
#[derive(Debug)]
pub struct FieldOutput<'call, const WIDTH: usize> {
    bytes: &'call mut [MaybeUninit<u8>; WIDTH],
}

impl<'call, const WIDTH: usize> FieldOutput<'call, WIDTH> {
    pub fn new(bytes: &'call mut [MaybeUninit<u8>]) -> Result<Self, FieldOutputError> {
        let bytes = bytes.try_into().map_err(|_| FieldOutputError::WrongWidth)?;
        Ok(Self { bytes })
    }
}

/// A field's bytes, computed and not yet written anywhere.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FieldPlan<const WIDTH: usize> {
    bytes: [u8; WIDTH],
}

impl<const WIDTH: usize> FieldPlan<WIDTH> {
    /// Copies the field into `output`. Returns nothing on purpose: no function that touches the
    /// output may fail (playbook 1b).
    pub fn write(&self, output: FieldOutput<'_, WIDTH>) {
        for (slot, &byte) in output.bytes.iter_mut().zip(&self.bytes) {
            slot.write(byte);
        }
    }

    /// The planned bytes, for tests.
    pub fn bytes(&self) -> &[u8; WIDTH] {
        &self.bytes
    }
}

/// The four bytes `PanicJournalPut32` writes, least significant first.
pub fn plan_put_32(value: u32) -> FieldPlan<Word32Bytes> {
    FieldPlan {
        bytes: value.to_le_bytes(),
    }
}

/// The eight bytes `PanicJournalPut64` writes, least significant first.
pub fn plan_put_64(value: u64) -> FieldPlan<Word64Bytes> {
    FieldPlan {
        bytes: value.to_le_bytes(),
    }
}

/// The 32-bit little-endian value in `bytes`, which must be exactly four bytes: the C++ read exactly
/// four through a raw pointer, so a buffer of any other length is refused (`None`), never read past.
pub fn get_32(bytes: &[u8]) -> Option<u32> {
    <[u8; Word32Bytes]>::try_from(bytes)
        .ok()
        .map(u32::from_le_bytes)
}

/// The 64-bit little-endian value in `bytes`, which must be exactly eight bytes; any other length is
/// refused.
pub fn get_64(bytes: &[u8]) -> Option<u64> {
    <[u8; Word64Bytes]>::try_from(bytes)
        .ok()
        .map(u64::from_le_bytes)
}

#[cfg(test)]
mod tests {
    use super::*;
    extern crate alloc;
    use alloc::vec;

    const ReservedSequence: u64 = u64::MAX;

    fn slot(valid: bool, blank: bool, recognized: bool, sequence: u64) -> SlotSummary {
        SlotSummary {
            valid,
            blank,
            recognized,
            sequence,
        }
    }

    #[test]
    fn two_blank_slots_admit_the_first_write() {
        assert!(journal_writable(
            &slot(false, true, false, 0),
            &slot(false, true, false, 0)
        ));
    }

    #[test]
    fn one_recognized_slot_admits_only_a_blank_partner() {
        let recognized = slot(false, false, true, 0);
        let blank = slot(false, true, false, 0);
        let garbage = slot(false, false, false, 0);
        assert!(journal_writable(&recognized, &blank));
        assert!(journal_writable(&blank, &recognized));
        assert!(!journal_writable(&recognized, &garbage));
        assert!(!journal_writable(&garbage, &garbage));
        assert!(!journal_writable(&recognized, &recognized));
    }

    #[test]
    fn a_valid_slot_admits_a_write_unless_the_sequences_tie() {
        let older = slot(true, false, true, 1);
        let newer = slot(true, false, true, ReservedSequence);
        assert!(journal_writable(&older, &newer));
        assert!(!journal_writable(&older, &older));
        assert!(journal_writable(&older, &slot(false, false, false, 0)));
        assert!(journal_writable(&slot(false, false, false, 0), &older));
    }

    #[test]
    fn fields_are_little_endian() {
        assert_eq!(plan_put_32(0x0403_0201).bytes(), &[1, 2, 3, 4]);
        assert_eq!(
            plan_put_64(0x0807_0605_0403_0201).bytes(),
            &[1, 2, 3, 4, 5, 6, 7, 8]
        );
        assert_eq!(get_32(&[1, 2, 3, 4]), Some(0x0403_0201));
        assert_eq!(get_32(&[1, 2, 3, 4, 99]), None);
        assert_eq!(
            get_64(&[1, 2, 3, 4, 5, 6, 7, 8]),
            Some(0x0807_0605_0403_0201)
        );
        assert_eq!(get_32(&[1, 2, 3]), None);
        assert_eq!(get_64(&[0; 7]), None);
        assert_eq!(get_64(&[0; 9]), None);
    }

    #[test]
    fn output_takes_only_its_exact_width() {
        for length in [0usize, 1, 3, 4, 5, 8] {
            let mut storage = vec![MaybeUninit::<u8>::uninit(); length];
            assert_eq!(
                FieldOutput::<4>::new(&mut storage).map(|_| ()),
                if length == 4 {
                    Ok(())
                } else {
                    Err(FieldOutputError::WrongWidth)
                }
            );
        }
        // API shape only: never-initialized storage is written through MaybeUninit::write.
        let mut storage = [MaybeUninit::<u8>::uninit(); 8];
        let Ok(output) = FieldOutput::<8>::new(&mut storage) else {
            unreachable!("the storage is exactly eight bytes");
        };
        plan_put_64(1).write(output);
    }
}
