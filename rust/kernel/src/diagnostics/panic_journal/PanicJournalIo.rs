//! Sector protocol for panic_journal.h. See docs/os-concepts/crash-surviving-records.md.
//! The caller owns all storage. Each step returns before any device access.
#![forbid(unsafe_code)]

use super::PanicJournalFormat::{
    SlotSummary, get_32, get_64, journal_writable, plan_put_32, plan_put_64,
};
use brook_shared::utilities::checksums::Crc32::{Crc32Initial, crc32, crc32_update};
use core::mem::MaybeUninit;
use core::ops::Range;

pub(crate) const SectorBytes: u32 = 512;
pub(crate) const MaximumBytes: u32 = 65536;
const SlotSectors: u32 = 1 + MaximumBytes / SectorBytes;
const Magic: &[u8] = b"BRKPAN01";
const Version: Range<usize> = 8..12;
const VersionNumber: u32 = 1;
const Length: Range<usize> = 12..16;
const Sequence: Range<usize> = 16..24;
const PayloadChecksum: Range<usize> = 24..28;
const HeaderChecksum: Range<usize> = 28..32;

#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PanicJournalOutcome {
    Ok,
    Invalid,
    ReadFailed,
    NoValidRecord,
    Ambiguous,
    Exhausted,
    WriteFailed,
    FlushFailed,
    VerifyFailed,
}

#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PanicJournalAction {
    Finished,
    ReadSector,
    WriteSector,
    Flush,
}

use PanicJournalAction::*;
use PanicJournalOutcome as Outcome;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PanicJournalSlot {
    pub sequence: u64,
    pub bytes: u32,
    pub checksum: u32,
    pub valid: u8,
    pub blank: u8,
    pub recognized: u8,
}

// Avoid even the debug-build panic hooks in copy_from_slice on the panic path.
fn put_field(destination: &mut [u8], source: &[u8]) -> Option<()> {
    if destination.len() != source.len() {
        return None;
    }
    for (byte, &value) in destination.iter_mut().zip(source) {
        *byte = value;
    }
    Some(())
}

impl PanicJournalSlot {
    fn summary(self) -> SlotSummary {
        SlotSummary {
            sequence: self.sequence,
            valid: self.valid == 1,
            blank: self.blank == 1,
            recognized: self.recognized == 1,
        }
    }

    fn consistent(self) -> bool {
        match (self.valid, self.blank, self.recognized) {
            (1, 0, 1) => self.sequence != 0 && (1..=MaximumBytes).contains(&self.bytes),
            (0, 0, 0 | 1) | (0, 1, 0) => {
                self.sequence == 0 && self.bytes == 0 && self.checksum == 0
            }
            _ => false,
        }
    }

    /// Only these two flags are visible until the entire payload has passed verification.
    fn partial(self) -> Self {
        Self {
            blank: self.blank,
            recognized: self.recognized,
            ..Self::default()
        }
    }

    fn decode(sector: &mut [u8]) -> Option<Self> {
        let mut record = Self {
            blank: u8::from(sector.iter().all(|&byte| byte == 0)),
            ..Self::default()
        };
        if !sector.starts_with(Magic) || get_32(sector.get(Version)?)? != VersionNumber {
            return Some(record);
        }
        record.recognized = 1;
        let stored = get_32(sector.get(HeaderChecksum)?)?;
        sector.get_mut(HeaderChecksum)?.fill(0);
        if crc32(sector) != stored {
            return Some(record);
        }
        let candidate = Self {
            valid: 1,
            sequence: get_64(sector.get(Sequence)?)?,
            bytes: get_32(sector.get(Length)?)?,
            checksum: get_32(sector.get(PayloadChecksum)?)?,
            ..record
        };
        Some(if candidate.consistent() {
            candidate
        } else {
            record
        })
    }

    fn encode(self, sector: &mut [u8]) -> Option<()> {
        sector.fill(0);
        put_field(sector.get_mut(..Magic.len())?, Magic)?;
        put_field(sector.get_mut(Version)?, plan_put_32(VersionNumber).bytes())?;
        put_field(sector.get_mut(Length)?, plan_put_32(self.bytes).bytes())?;
        put_field(
            sector.get_mut(Sequence)?,
            plan_put_64(self.sequence).bytes(),
        )?;
        put_field(
            sector.get_mut(PayloadChecksum)?,
            plan_put_32(self.checksum).bytes(),
        )?;
        let checksum = crc32(sector);
        put_field(
            sector.get_mut(HeaderChecksum)?,
            plan_put_32(checksum).bytes(),
        )?;
        Some(())
    }
}

const Inspect: u32 = 1;
const Read: u32 = 2;
const Write: u32 = 3;
const Reinspect: u32 = 4;
// Set only once both slots have been inspected and a read target selected.
const ReadCopy: u32 = 5;

// Each phase identifies the last successful request, whose result we now consume.
#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
enum Phase {
    InspectHeader,
    InspectPayload,
    CopyPayload,
    WritePayload,
    FlushPayload,
    VerifyPayload,
    WriteHeader,
    FlushHeader,
}
use Phase::*;

impl TryFrom<u32> for Phase {
    type Error = ();
    fn try_from(code: u32) -> Result<Self, ()> {
        [
            InspectHeader,
            InspectPayload,
            CopyPayload,
            WritePayload,
            FlushPayload,
            VerifyPayload,
            WriteHeader,
            FlushHeader,
        ]
        .get(code as usize)
        .copied()
        .ok_or(())
    }
}

/// During the second inspection, saved holds slot zero. During readback after publication it
/// holds the expected record. No addresses, Rust references, bools or enums cross back into Rust.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct PanicJournalCursor {
    saved: PanicJournalSlot,
    current: PanicJournalSlot,
    operation: u32,
    phase: u32,
    slot: u32,
    rank: u32,
    length: u32,
    offset: u32,
    // Only the copy phase can advance the initialized output prefix.
    initialized: u32,
    running: u32,
    check: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct PanicJournalStep {
    pub cursor: PanicJournalCursor,
    pub record: PanicJournalSlot,
    pub sector: u32,
    pub action: PanicJournalAction,
    pub outcome: PanicJournalOutcome,
    /// Output bytes initialized by this advance alone (zero for begin).
    pub copied_bytes: u32,
}

// On the panic path, both the carried state and the returned step must stay small.
const MaximumCursorBytes: usize = 256;
const _: () = assert!(core::mem::size_of::<PanicJournalCursor>() <= MaximumCursorBytes);
const _: () = assert!(core::mem::size_of::<PanicJournalStep>() <= MaximumCursorBytes);

fn finish(outcome: Outcome) -> PanicJournalStep {
    PanicJournalStep {
        cursor: PanicJournalCursor::default(),
        action: Finished,
        sector: 0,
        record: PanicJournalSlot::default(),
        outcome,
        copied_bytes: 0,
    }
}

pub fn invalid() -> PanicJournalStep {
    finish(Outcome::Invalid)
}

pub fn begin_inspect(slot: u32) -> PanicJournalStep {
    if slot > 1 {
        return invalid();
    }
    PanicJournalCursor {
        operation: Inspect,
        slot,
        ..Default::default()
    }
    .inspect()
}

pub fn begin_read(rank: u32, capacity: u32) -> PanicJournalStep {
    if rank > 1 {
        return invalid();
    }
    PanicJournalCursor {
        operation: Read,
        rank,
        length: capacity.min(MaximumBytes),
        ..Default::default()
    }
    .inspect()
}

pub fn begin_write(bytes: u32) -> PanicJournalStep {
    if !(1..=MaximumBytes).contains(&bytes) {
        return invalid();
    }
    PanicJournalCursor {
        operation: Write,
        length: bytes,
        ..Default::default()
    }
    .inspect()
}

impl PanicJournalCursor {
    // Detect accidental changes even to individually legal fields (e.g. a flipped target slot
    // or a skipped flush). This is not authentication. All ranges are checked independently.
    fn check_word(&self) -> u32 {
        let mut check = self.operation
            ^ self.phase
            ^ self.slot
            ^ self.rank
            ^ self.length
            ^ self.offset
            ^ self.initialized
            ^ self.running;
        for record in [self.saved, self.current] {
            check ^= (record.sequence as u32)
                ^ ((record.sequence >> u32::BITS) as u32)
                ^ record.bytes
                ^ record.checksum
                ^ u32::from_le_bytes([record.valid, record.blank, record.recognized, 0]);
        }
        check
    }

    fn request(mut self, phase: Phase) -> PanicJournalStep {
        self.phase = phase as u32;
        self.check = self.check_word();
        let action = match phase {
            FlushPayload | FlushHeader => Flush,
            WritePayload | WriteHeader => WriteSector,
            _ => ReadSector,
        };
        let base = self.slot.wrapping_mul(SlotSectors);
        let sector = match phase {
            FlushPayload | FlushHeader => 0,
            InspectHeader | WriteHeader => base,
            _ => base.wrapping_add(1).wrapping_add(self.offset / SectorBytes),
        };
        let record = if self.operation == Inspect {
            self.current.partial()
        } else {
            PanicJournalSlot::default()
        };
        PanicJournalStep {
            cursor: self,
            record,
            action,
            sector,
            outcome: Outcome::Ok,
            copied_bytes: 0,
        }
    }

    fn inspect(mut self) -> PanicJournalStep {
        self.offset = 0;
        self.running = Crc32Initial;
        self.current = PanicJournalSlot::default();
        self.request(InspectHeader)
    }

    fn inspected(mut self, payload: &[u8], sector: &mut [u8]) -> Option<PanicJournalStep> {
        match self.operation {
            Inspect => {
                return Some(PanicJournalStep {
                    record: self.current,
                    ..finish(Outcome::Ok)
                });
            }
            Reinspect => {
                return Some(finish(if self.current == self.saved {
                    Outcome::Ok
                } else {
                    Outcome::VerifyFailed
                }));
            }
            Read | Write => (),
            _ => return None,
        }
        if self.slot == 0 {
            self.saved = self.current;
            self.slot = 1;
            return Some(self.inspect());
        }
        let first = self.saved;
        let second = self.current;
        if first.valid == 1 && first.sequence == second.sequence {
            return Some(finish(Outcome::Ambiguous));
        }
        // Invalid records always have sequence zero.
        let newest = u32::from(second.sequence > first.sequence);
        self.offset = 0;
        self.running = Crc32Initial;
        match self.operation {
            Read => {
                self.slot = newest ^ self.rank;
                self.current = if self.slot == 0 { first } else { second };
                if self.current.valid == 0 {
                    return Some(finish(Outcome::NoValidRecord));
                }
                if self.length < self.current.bytes {
                    return None;
                }
                self.operation = ReadCopy;
                Some(self.request(CopyPayload))
            }
            Write => {
                if !journal_writable(&first.summary(), &second.summary()) {
                    return Some(finish(Outcome::NoValidRecord));
                }
                let previous = first.sequence.max(second.sequence);
                let Some(sequence) = previous.checked_add(1) else {
                    return Some(finish(Outcome::Exhausted));
                };
                self.slot = if previous == 0 {
                    1 ^ u32::from(first.blank)
                } else {
                    1 ^ newest
                };
                self.current = PanicJournalSlot {
                    sequence,
                    bytes: self.length,
                    checksum: crc32(payload),
                    valid: 1,
                    recognized: 1,
                    blank: 0,
                };
                self.write_payload(payload, sector)
            }
            _ => None,
        }
    }

    fn chunk(&self) -> Option<Range<usize>> {
        if self.current.valid != 1
            || self.offset >= self.current.bytes
            || !self.offset.is_multiple_of(SectorBytes)
        {
            return None;
        }
        let end = self
            .offset
            .checked_add(SectorBytes)?
            .min(self.current.bytes);
        Some(self.offset as usize..end as usize)
    }

    fn write_payload(self, payload: &[u8], sector: &mut [u8]) -> Option<PanicJournalStep> {
        let bytes = payload.get(self.chunk()?)?;
        sector.fill(0);
        put_field(sector.get_mut(..bytes.len())?, bytes)?;
        Some(self.request(WritePayload))
    }

    fn consume(
        mut self,
        phase: Phase,
        sector: &mut [u8],
        payload: &[u8],
        output: &mut [MaybeUninit<u8>],
    ) -> Option<PanicJournalStep> {
        let range = self.chunk()?;
        let bytes = sector.get(..range.len())?;
        let copied_bytes = if phase == CopyPayload {
            let count = u32::try_from(bytes.len()).ok()?;
            let initialized = self.initialized.checked_add(count)?;
            for (destination, &byte) in output.get_mut(range.clone())?.iter_mut().zip(bytes) {
                destination.write(byte);
            }
            self.initialized = initialized;
            count
        } else {
            0
        };
        self.offset = u32::try_from(range.end).ok()?;
        self.running = crc32_update(self.running, bytes);
        if self.offset < self.current.bytes {
            return Some(PanicJournalStep {
                copied_bytes,
                ..self.request(phase)
            });
        }
        let matches = !self.running == self.current.checksum;
        if phase == InspectPayload {
            if !matches {
                self.current = self.current.partial();
            }
            return self.inspected(payload, sector);
        }
        if !matches {
            return Some(PanicJournalStep {
                copied_bytes,
                ..finish(Outcome::VerifyFailed)
            });
        }
        if phase == CopyPayload {
            if self.initialized != self.current.bytes {
                return None;
            }
            return Some(PanicJournalStep {
                record: self.current,
                copied_bytes,
                ..finish(Outcome::Ok)
            });
        }
        self.current.encode(sector)?;
        Some(self.request(WriteHeader))
    }

    fn next(
        mut self,
        sector: &mut [u8],
        payload: &[u8],
        output: &mut [MaybeUninit<u8>],
    ) -> Option<PanicJournalStep> {
        if self.check != self.check_word()
            || self.slot > 1
            || self.rank > 1
            || self.length > MaximumBytes
            || sector.len() != SectorBytes as usize
            || !self.saved.consistent()
            || !self.current.consistent()
        {
            return None;
        }
        match self.operation {
            Inspect if self.length == 0 && payload.is_empty() && output.is_empty() => (),
            Read | ReadCopy if payload.is_empty() && output.len() == self.length as usize => (),
            Write | Reinspect
                if self.length != 0
                    && self.length as usize == payload.len()
                    && output.is_empty() => {}
            _ => return None,
        }
        let phase = Phase::try_from(self.phase).ok()?;
        // Inspection offsets describe media already checked, not output already written.
        // Validate phase and progress independently of the accidental-corruption check word.
        if phase == CopyPayload {
            if self.operation != ReadCopy
                || self.initialized != self.offset
                || self.current.bytes > self.length
            {
                return None;
            }
        } else if self.operation == ReadCopy || self.initialized != 0 {
            return None;
        }
        if matches!(phase, InspectPayload | CopyPayload | VerifyPayload)
            && self.offset == 0
            && self.running != Crc32Initial
        {
            return None;
        }
        match phase {
            InspectHeader
                if self.offset == 0
                    && self.running == Crc32Initial
                    && self.current == PanicJournalSlot::default() =>
            {
                self.current = PanicJournalSlot::decode(sector)?;
                if self.current.valid == 0 {
                    return self.inspected(payload, sector);
                }
                Some(self.request(InspectPayload))
            }
            InspectPayload => self.consume(phase, sector, payload, output),
            CopyPayload => self.consume(phase, sector, payload, output),
            _ if self.operation != Write || self.current.bytes != self.length => None,
            WritePayload => {
                self.offset = u32::try_from(self.chunk()?.end).ok()?;
                if self.offset == self.length {
                    return Some(self.request(FlushPayload));
                }
                self.write_payload(payload, sector)
            }
            FlushPayload if self.offset == self.length => {
                self.offset = 0;
                self.running = Crc32Initial;
                Some(self.request(VerifyPayload))
            }
            VerifyPayload => self.consume(phase, sector, payload, output),
            WriteHeader if self.offset == self.length => Some(self.request(FlushHeader)),
            FlushHeader if self.offset == self.length => {
                self.operation = Reinspect;
                self.saved = self.current;
                Some(self.inspect())
            }
            _ => None,
        }
    }
}

/// Continue the exact preceding request with the same buffers and cursor. The check word
/// detects accidental changes; it cannot authenticate a forged sequence of steps.
pub fn advance(
    cursor: PanicJournalCursor,
    sector: &mut [u8],
    payload: &[u8],
    output: &mut [MaybeUninit<u8>],
) -> PanicJournalStep {
    cursor.next(sector, payload, output).unwrap_or_else(invalid)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn refused(cursor: PanicJournalCursor) {
        let mut sector = [0xaa; SectorBytes as usize];
        let step = advance(cursor, &mut sector, &[], &mut []);
        assert_eq!((step.action, step.outcome), (Finished, Outcome::Invalid));
        assert!(sector.iter().all(|&byte| byte == 0xaa));
    }

    #[test]
    fn validates_operations_and_cursor_before_using_sector() {
        assert_eq!(begin_inspect(2).outcome, Outcome::Invalid);
        assert_eq!(begin_read(2, 0).outcome, Outcome::Invalid);
        assert_eq!(begin_write(0).outcome, Outcome::Invalid);
        assert_eq!(begin_write(MaximumBytes + 1).outcome, Outcome::Invalid);
        let mut cursor = begin_inspect(1).cursor;
        cursor.slot = 0;
        refused(cursor);
        for cursor in [
            PanicJournalCursor {
                phase: u32::MAX,
                ..cursor
            },
            PanicJournalCursor {
                phase: WriteHeader as u32,
                ..cursor
            },
            PanicJournalCursor {
                operation: 0,
                ..cursor
            },
            PanicJournalCursor {
                offset: u32::MAX,
                ..cursor
            },
            PanicJournalCursor { slot: 2, ..cursor },
            PanicJournalCursor {
                current: PanicJournalSlot {
                    valid: 2,
                    ..Default::default()
                },
                ..cursor
            },
        ] {
            refused(PanicJournalCursor {
                check: cursor.check_word(),
                ..cursor
            });
        }
        let mut sector = [0; SectorBytes as usize];
        assert_eq!(
            advance(begin_write(1).cursor, &mut sector, &[], &mut []).outcome,
            Outcome::Invalid
        );
        assert_eq!(
            advance(begin_inspect(0).cursor, &mut [], &[], &mut []).outcome,
            Outcome::Invalid
        );
    }

    #[test]
    fn inspection_progress_is_not_copy_progress() {
        let payload = [42; SectorBytes as usize + 1];
        let mut sector = [0; SectorBytes as usize];
        let mut output = [MaybeUninit::uninit(); SectorBytes as usize + 1];
        let mut step = begin_read(0, payload.len() as u32);
        for (address, sequence) in [
            (0, 1),
            (1, 0),
            (2, 0),
            (SlotSectors, 2),
            (SlotSectors + 1, 0),
        ] {
            assert_eq!((step.action, step.sector), (ReadSector, address));
            if sequence == 0 {
                sector.fill(42);
            } else {
                assert!(
                    PanicJournalSlot {
                        sequence,
                        bytes: payload.len() as u32,
                        checksum: crc32(&payload),
                        valid: 1,
                        recognized: 1,
                        blank: 0,
                    }
                    .encode(&mut sector)
                    .is_some()
                );
            }
            step = advance(step.cursor, &mut sector, &[], &mut output);
        }
        assert_eq!((step.action, step.sector), (ReadSector, SlotSectors + 2));
        assert_eq!(step.cursor.offset, SectorBytes);
        assert_eq!(step.cursor.phase, InspectPayload as u32);
        let mut cursor = step.cursor;
        // The original XOR check accepts these compensating changes. The output is
        // still uninitialized here, so never inspect it to detect the old false Ok.
        cursor.phase = CopyPayload as u32;
        cursor.saved.checksum ^= InspectPayload as u32 ^ CopyPayload as u32;
        assert_eq!(cursor.check, cursor.check_word());
        let rejected = advance(cursor, &mut sector, &[], &mut output);
        assert_eq!(
            (rejected.action, rejected.outcome),
            (Finished, Outcome::Invalid)
        );
        assert_eq!(rejected.copied_bytes, 0);
        // Even if the operation tag is also changed, inspection has not copied
        // the prefix. Recompute the check to isolate the progress invariant.
        cursor.operation = ReadCopy;
        cursor.check = cursor.check_word();
        let rejected = advance(cursor, &mut sector, &[], &mut output);
        assert_eq!(
            (rejected.action, rejected.outcome),
            (Finished, Outcome::Invalid)
        );
        assert_eq!(rejected.copied_bytes, 0);

        // Continue the unmodified inspection. A genuine copy starts at zero and
        // cannot switch back to inspection after initializing the first sector.
        let first_copy = advance(step.cursor, &mut sector, &[], &mut output);
        assert_eq!(first_copy.cursor.phase, CopyPayload as u32);
        assert_eq!(first_copy.cursor.initialized, 0);
        assert_eq!(first_copy.copied_bytes, 0);
        let next_copy = advance(first_copy.cursor, &mut sector, &[], &mut output);
        assert_eq!(next_copy.cursor.initialized, SectorBytes);
        assert_eq!(next_copy.copied_bytes, SectorBytes);
        for mut cursor in [
            PanicJournalCursor {
                phase: InspectPayload as u32,
                ..next_copy.cursor
            },
            PanicJournalCursor {
                initialized: 0,
                ..next_copy.cursor
            },
            PanicJournalCursor {
                offset: 0,
                ..next_copy.cursor
            },
        ] {
            cursor.check = cursor.check_word();
            let rejected = advance(cursor, &mut sector, &[], &mut output);
            assert_eq!(
                (rejected.action, rejected.outcome),
                (Finished, Outcome::Invalid)
            );
            assert_eq!(rejected.copied_bytes, 0);
        }
        let complete = advance(next_copy.cursor, &mut sector, &[], &mut output);
        assert_eq!((complete.action, complete.outcome), (Finished, Outcome::Ok));
        assert_eq!(complete.copied_bytes, 1);
        assert_eq!(complete.record.bytes, payload.len() as u32);
    }

    #[test]
    fn inspection_refuses_copy_operation_and_initialized_progress() {
        // A real valid header would produce a payload read. Forging the operation or output
        // progress before reading it must fail at the phase/progress guard in next(), before
        // inspected() is reachable. This isolates the non-copy guard from the operation match.
        let payload = [42_u8];
        let mut sector = [0; SectorBytes as usize];
        assert!(
            PanicJournalSlot {
                sequence: 1,
                bytes: payload.len() as u32,
                checksum: crc32(&payload),
                valid: 1,
                recognized: 1,
                blank: 0,
            }
            .encode(&mut sector)
            .is_some()
        );
        let header = sector;
        let mut output = [MaybeUninit::uninit(); 1];
        let start = begin_read(0, 1).cursor;
        for mut cursor in [
            PanicJournalCursor {
                operation: ReadCopy,
                ..start
            },
            PanicJournalCursor {
                initialized: 1,
                ..start
            },
        ] {
            cursor.check = cursor.check_word();
            let step = advance(cursor, &mut sector, &[], &mut output);
            assert_eq!((step.action, step.outcome), (Finished, Outcome::Invalid));
            assert_eq!(step.copied_bytes, 0);
            assert!(sector == header);
        }
    }

    #[test]
    fn inspected_accepts_only_inspection_operations() {
        // Check the dispatch itself, independent of the caller's phase and buffer guards.
        let mut sector = [0; SectorBytes as usize];
        let cursor = PanicJournalCursor {
            operation: ReadCopy,
            length: 1,
            saved: PanicJournalSlot {
                blank: 1,
                ..Default::default()
            },
            current: PanicJournalSlot {
                blank: 1,
                ..Default::default()
            },
            ..Default::default()
        };
        assert!(cursor.inspected(&[42], &mut sector).is_none());
        let second = PanicJournalCursor { slot: 1, ..cursor };
        assert!(second.inspected(&[42], &mut sector).is_none());
    }

    #[test]
    fn copying_requires_a_selected_read_even_at_offset_zero() {
        let payload = [42_u8];
        let mut sector = [0; SectorBytes as usize];
        let mut output = [MaybeUninit::uninit(); 1];
        assert!(
            PanicJournalSlot {
                sequence: 1,
                bytes: payload.len() as u32,
                checksum: crc32(&payload),
                valid: 1,
                recognized: 1,
                blank: 0,
            }
            .encode(&mut sector)
            .is_some()
        );
        let inspection = advance(begin_read(0, 1).cursor, &mut sector, &[], &mut output);
        assert_eq!((inspection.action, inspection.sector), (ReadSector, 1));
        assert_eq!(inspection.cursor.operation, Read);
        assert_eq!(inspection.cursor.offset, 0);
        assert_eq!(inspection.cursor.initialized, 0);
        // Both progress guards are deliberately redundant: initialized != offset and the
        // final initialized != current.bytes each constrain copy completion. Likewise,
        // current.bytes > length and the bounded output slice both refuse insufficient output.
        // Here both counters are zero, the output fits and the payload CRC is correct. Only
        // the operation guard stops a copy of the still-unselected first slot.
        let mut forged = PanicJournalCursor {
            phase: CopyPayload as u32,
            ..inspection.cursor
        };
        forged.check = forged.check_word();
        sector.fill(payload[0]);
        let step = advance(forged, &mut sector, &[], &mut output);
        assert_eq!((step.action, step.outcome), (Finished, Outcome::Invalid));
        assert_eq!(step.copied_bytes, 0);
    }

    #[test]
    fn two_flushes_and_independent_readback() {
        let payload = [42; SectorBytes as usize + 1];
        let mut sector = [0; SectorBytes as usize];
        let mut step = begin_write(payload.len() as u32);
        for (action, address) in [
            (ReadSector, 0),
            (ReadSector, SlotSectors),
            (WriteSector, 1),
            (WriteSector, 2),
            (Flush, 0),
            (ReadSector, 1),
            (ReadSector, 2),
        ] {
            assert_eq!((step.action, step.sector), (action, address));
            if action == ReadSector && (address == 1 || address == 2) {
                sector.fill(42);
            }
            if action == WriteSector && address == 2 {
                assert_eq!(sector[0], 42);
                assert!(sector[1..].iter().all(|&byte| byte == 0));
            }
            step = advance(step.cursor, &mut sector, &payload, &mut []);
        }
        assert_eq!((step.action, step.sector), (WriteSector, 0));
        let header = sector;
        for action in [WriteSector, Flush, ReadSector, ReadSector, ReadSector] {
            assert_eq!(step.action, action);
            if action == ReadSector && step.sector != 0 {
                sector.fill(42);
            }
            step = advance(step.cursor, &mut sector, &payload, &mut []);
        }
        assert_eq!((step.action, step.outcome), (Finished, Outcome::Ok));

        let mut output = [MaybeUninit::uninit(); SectorBytes as usize + 1];
        let mut step = begin_read(0, payload.len() as u32);
        for address in [0, 1, 2, SlotSectors, 1, 2] {
            assert_eq!((step.action, step.sector), (ReadSector, address));
            sector = match address {
                0 => header,
                SlotSectors => [0; SectorBytes as usize],
                _ => [42; SectorBytes as usize],
            };
            step = advance(step.cursor, &mut sector, &[], &mut output);
        }
        assert_eq!((step.action, step.outcome), (Finished, Outcome::Ok));
        assert_eq!(step.record.sequence, 1);
        assert_eq!(step.record.checksum, crc32(&payload));
    }
}
