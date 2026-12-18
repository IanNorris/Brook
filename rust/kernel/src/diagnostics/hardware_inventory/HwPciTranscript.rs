//! Replay of the PCI function formatter over the configuration reads the C++ facade has made so far.
//!
//! The formatter reads registers one at a time, and each read may depend on the one before, so it
//! cannot be a plain value function over a snapshot. Instead the facade drives it: each call replays
//! the whole format from the caller's text state, answering every read from a transcript of the
//! values read earlier. The first read with no recorded value is the next register the facade must
//! read, and the replay reports it (`NeedRegister`). A snapshot of the whole space is not used: it
//! would read registers the original never touches. Design: notes/rust-port/design/123-io-template.md,
//! section #121.
//! Concept: docs/os-concepts/pci-configuration-space.md.
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

use super::HwPciFunction::{PciFunctionAddress, format_pci_function};
use super::HwPciRegisters::{
    PciCapabilityVisitLimit, PciConfigOffset, PciExtendedCapabilityVisitLimit,
    PciUnreadableRegister,
};
use super::HwText::{HwText, HwTextState, Terminator};

/// Bytes of one recorded value: a little-endian dword, as the facade's `uint32_t` array lays it out.
pub(crate) const TranscriptValueBytes: usize = 4;

/// The most configuration reads one formatter call makes, which sizes the facade's transcript. The
/// worst case is a bridge with both windows 64-bit (16 reads before any list), 48 capability visits
/// of at most 5 reads (a PCIe capability header and four payload words), and 96 extended visits of
/// at most 14 (a resizable BAR header, its control, and six entries of two dwords). The worst-case
/// test below makes exactly this many reads, so the bound is tight.
pub const PciFixedReadBound: usize = 16;
pub const PciCapabilityReadBound: usize = 5;
pub const PciExtendedReadBound: usize = 14;
pub const PciReadTranscriptCapacity: usize = PciFixedReadBound
    + (PciCapabilityVisitLimit as usize) * PciCapabilityReadBound
    + (PciExtendedCapabilityVisitLimit as usize) * PciExtendedReadBound;

/// The reads recorded so far, answered in order. Once the values run out, the first read that has no
/// value is recorded, and it and every later read return `PciUnreadableRegister`: the replay is then
/// discarded, and the caller reads the recorded offset next.
pub struct PciReadTranscript<'values> {
    values: &'values [u8],
    next: usize,
    first_missing: Option<PciConfigOffset>,
}

impl<'values> PciReadTranscript<'values> {
    /// A transcript over `values`, little-endian dwords; `None` when the bytes are not whole dwords.
    pub fn new(values: &'values [u8]) -> Option<Self> {
        if !values.len().is_multiple_of(TranscriptValueBytes) {
            return None;
        }
        Some(Self {
            values,
            next: 0,
            first_missing: None,
        })
    }

    /// The next recorded value, or `PciUnreadableRegister` after recording `offset` as missing.
    pub fn read(&mut self, offset: PciConfigOffset) -> u32 {
        let start = self.next.wrapping_mul(TranscriptValueBytes);
        let end = start.wrapping_add(TranscriptValueBytes);
        let recorded = self
            .values
            .get(start..end)
            .and_then(|bytes| <[u8; TranscriptValueBytes]>::try_from(bytes).ok());
        match recorded {
            Some(bytes) => {
                self.next = self.next.wrapping_add(1);
                u32::from_le_bytes(bytes)
            }
            None => {
                if self.first_missing.is_none() {
                    self.first_missing = Some(offset);
                }
                PciUnreadableRegister
            }
        }
    }

    /// The first offset read without a recorded value, if any.
    pub fn first_missing(&self) -> Option<PciConfigOffset> {
        self.first_missing
    }
}

/// What one replay decided: the formatter finished with this text state, or it needs the value of
/// this offset next (the text is then not kept).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PciFormatStep {
    Finished(HwTextState),
    NeedRegister(PciConfigOffset),
}

/// A replay that was refused before any formatting: the text state does not fit the buffer, or the
/// transcript is not whole dwords.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PciReplayError {
    StateOutsideBuffer,
    TranscriptNotWhole,
}

/// Replays the formatter from the text state `state` (the C++ object's state, unchanged since the
/// call began), over the recorded reads `values`. On `NeedRegister` the buffer's text is the state's
/// text again: the terminator is written back at the state's length, so the caller's text is valid.
pub fn replay_pci_function(
    buffer: &mut [MaybeUninit<u8>],
    state: HwTextState,
    address: PciFunctionAddress,
    extended: bool,
    values: &[u8],
) -> Result<PciFormatStep, PciReplayError> {
    let mut transcript =
        PciReadTranscript::new(values).ok_or(PciReplayError::TranscriptNotWhole)?;
    let incoming_length =
        usize::try_from(state.length).map_err(|_| PciReplayError::StateOutsideBuffer)?;
    let step = {
        let mut text =
            HwText::resume(buffer, state).map_err(|_| PciReplayError::StateOutsideBuffer)?;
        format_pci_function(
            &mut text,
            address,
            &mut |offset| transcript.read(offset),
            extended,
        );
        match transcript.first_missing() {
            None => PciFormatStep::Finished(text.state()),
            Some(offset) => PciFormatStep::NeedRegister(offset),
        }
    };
    if let PciFormatStep::NeedRegister(_) = step {
        // The formatter wrote over the terminator at the incoming length; put it back.
        if let Some(slot) = buffer.get_mut(incoming_length) {
            slot.write(Terminator);
        }
    }
    Ok(step)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    /// The word index of a configuration offset in the test spaces.
    fn slot(offset: u32) -> usize {
        (offset / 4) as usize
    }

    fn as_bytes(values: &[u32]) -> Vec<u8> {
        values
            .iter()
            .flat_map(|value| value.to_le_bytes())
            .collect()
    }

    /// The C++ corpus's worst-case space (src/tests/rust_parity/hw_inventory_pci/HwInventoryPciCorpus.h,
    /// WorstCaseConfig): a bridge, 48 PCIe capabilities in a loop, 96 resizable BARs.
    fn worst_case_space() -> Vec<u32> {
        let mut words = vec![0u32; 1024];
        words[slot(0x00)] = 0x220610de;
        words[slot(0x04)] = 0x00100007;
        words[slot(0x08)] = 0x060400a1;
        words[slot(0x0c)] = 0x00010000;
        words[slot(0x10)] = 0xe000000c;
        words[slot(0x14)] = 1;
        words[slot(0x18)] = 0x00030100;
        words[slot(0x1c)] = 0x0000f101;
        words[slot(0x20)] = 0xf700f600;
        words[slot(0x24)] = 0xf1f1e001;
        words[slot(0x28)] = 1;
        words[slot(0x2c)] = 1;
        words[slot(0x30)] = 0x00010001;
        words[slot(0x34)] = 0x40;
        words[slot(0x3c)] = 0x01ff;
        words[slot(0x40)] = 0x00024410;
        words[slot(0x44)] = 0x00024010;
        for visit in 0..96u32 {
            let offset = 0x100 + 0x10 * visit;
            let next = offset + 0x10;
            words[(offset / 4) as usize] = (next << 20) | (1 << 16) | 0x0015;
            words[((offset + 8) / 4) as usize] = 6 << 5;
        }
        words
    }

    /// Drives the replay the way the C++ facade does: answer each NeedRegister from the space until the
    /// replay finishes. Returns the number of reads and the final step; a replay that keeps asking
    /// past twice the capacity is returned as it stands, so a test fails instead of looping.
    fn drive(space: &[u32], capacity: usize) -> Result<(usize, PciFormatStep), PciReplayError> {
        let address = PciFunctionAddress {
            bus: 0x2a,
            device: 0x1f,
            function: 7,
        };
        let state = HwTextState {
            length: 0,
            overflow: false,
        };
        let mut storage = vec![MaybeUninit::<u8>::uninit(); capacity];
        let mut values: Vec<u32> = Vec::new();
        loop {
            let bytes = as_bytes(&values);
            match replay_pci_function(&mut storage, state, address, true, &bytes)? {
                PciFormatStep::NeedRegister(offset)
                    if values.len() < 2 * PciReadTranscriptCapacity =>
                {
                    let value = space
                        .get(usize::from(offset.get()) / 4)
                        .copied()
                        .unwrap_or(PciUnreadableRegister);
                    values.push(value);
                }
                step => return Ok((values.len(), step)),
            }
        }
    }

    #[test]
    fn the_capacity_is_the_sum_of_the_worst_case_visits() {
        assert_eq!(PciReadTranscriptCapacity, 1600);
        assert_eq!(TranscriptValueBytes * PciReadTranscriptCapacity, 6400);
    }

    #[test]
    fn the_worst_case_makes_exactly_the_capacity_of_reads() {
        let space = worst_case_space();
        let driven = drive(&space, 16384);
        assert!(matches!(driven, Ok((_, PciFormatStep::Finished(_)))));
        assert!(matches!(driven, Ok((reads, _)) if reads == PciReadTranscriptCapacity));
    }

    #[test]
    fn a_transcript_must_be_whole_dwords() {
        assert!(PciReadTranscript::new(&[0u8, 0, 0]).is_none());
        assert!(PciReadTranscript::new(&[0u8, 0, 0, 0]).is_some());
    }

    #[test]
    fn reads_are_answered_in_order_then_the_first_missing_offset_is_recorded() {
        let bytes = as_bytes(&[0x11, 0x22]);
        let mut transcript = PciReadTranscript {
            values: &bytes,
            next: 0,
            first_missing: None,
        };
        assert_eq!(transcript.read(PciConfigOffset::new(0)), 0x11);
        assert_eq!(transcript.read(PciConfigOffset::new(4)), 0x22);
        assert_eq!(transcript.first_missing(), None);
        assert_eq!(
            transcript.read(PciConfigOffset::new(8)),
            PciUnreadableRegister
        );
        assert_eq!(
            transcript.read(PciConfigOffset::new(12)),
            PciUnreadableRegister
        );
        assert_eq!(transcript.first_missing(), Some(PciConfigOffset::new(8)));
    }

    #[test]
    fn a_refused_state_or_transcript_is_an_error_not_a_formatting() {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 4];
        let address = PciFunctionAddress {
            bus: 0,
            device: 0,
            function: 0,
        };
        let state = HwTextState {
            length: 0,
            overflow: false,
        };
        assert_eq!(
            replay_pci_function(&mut storage, state, address, false, &[0u8, 0, 0]),
            Err(PciReplayError::TranscriptNotWhole)
        );
        let outside = HwTextState {
            length: 9,
            overflow: false,
        };
        assert_eq!(
            replay_pci_function(&mut storage, outside, address, false, &[]),
            Err(PciReplayError::StateOutsideBuffer)
        );
    }
}
