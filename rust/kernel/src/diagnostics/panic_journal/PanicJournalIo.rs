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
}

fn finish(outcome: Outcome) -> PanicJournalStep {
    PanicJournalStep {
        cursor: PanicJournalCursor::default(),
        action: Finished,
        sector: 0,
        record: PanicJournalSlot::default(),
        outcome,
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
        }
    }

    fn inspect(mut self) -> PanicJournalStep {
        self.offset = 0;
        self.running = Crc32Initial;
        self.current = PanicJournalSlot::default();
        self.request(InspectHeader)
    }

    fn inspected(mut self, payload: &[u8], sector: &mut [u8]) -> Option<PanicJournalStep> {
        if self.operation == Inspect {
            return Some(PanicJournalStep {
                record: self.current,
                ..finish(Outcome::Ok)
            });
        }
        if self.operation == Reinspect {
            return Some(finish(if self.current == self.saved {
                Outcome::Ok
            } else {
                Outcome::VerifyFailed
            }));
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
        if self.operation == Read {
            self.slot = newest ^ self.rank;
            self.current = if self.slot == 0 { first } else { second };
            if self.current.valid == 0 {
                return Some(finish(Outcome::NoValidRecord));
            }
            if self.length < self.current.bytes {
                return None;
            }
            return Some(self.request(CopyPayload));
        }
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
        if phase == CopyPayload {
            for (destination, &byte) in output.get_mut(range.clone())?.iter_mut().zip(bytes) {
                destination.write(byte);
            }
        }
        self.offset = u32::try_from(range.end).ok()?;
        self.running = crc32_update(self.running, bytes);
        if self.offset < self.current.bytes {
            return Some(self.request(phase));
        }
        let matches = !self.running == self.current.checksum;
        if phase == InspectPayload {
            if !matches {
                self.current = self.current.partial();
            }
            return self.inspected(payload, sector);
        }
        if !matches {
            return Some(finish(Outcome::VerifyFailed));
        }
        if phase == CopyPayload {
            return Some(PanicJournalStep {
                record: self.current,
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
            Read if payload.is_empty() && output.len() == self.length as usize => (),
            Write | Reinspect
                if self.length != 0
                    && self.length as usize == payload.len()
                    && output.is_empty() => {}
            _ => return None,
        }
        let phase = Phase::try_from(self.phase).ok()?;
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
            CopyPayload if self.operation == Read => self.consume(phase, sector, payload, output),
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
