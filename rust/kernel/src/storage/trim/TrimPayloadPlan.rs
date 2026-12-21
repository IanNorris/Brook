//! Payloads of a TRIM plan: the ranges are packed into 512-byte blocks of 8-byte entries, and a
//! payload is submitted each time the scratch fills or the ranges run out. The walk is a step
//! function (sans-IO): each call fills one payload into the caller's scratch and returns where the
//! next one starts, so the caller submits it. Rust twin of TrimVisitPayloads in
//! src/kernel/src/ssd_trim_plan.h (task #48).
//! Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

use super::TrimAtaPlan::{
    TrimEntryBytes, TrimEntryMaxSectors, TrimPayloadBlockBytes, encode_entry,
};
use super::TrimRange::TrimRange;
use brook_shared::units::LogicalBlockAddress::LogicalBlockAddress;
use brook_shared::units::SectorCount::SectorCount;

/// Entries per payload block: 64 eight-byte entries fill one 512-byte block.
pub const TrimEntriesPerBlock: u32 = (TrimPayloadBlockBytes / TrimEntryBytes) as u32;
/// A range in a lent list is 16 little-endian bytes: the LBA, then the sector count.
pub const TrimRangeRecordBytes: usize = 16;
const RecordSectorsOffset: usize = 8;
const RecordFieldBytes: usize = 8;

/// Where the walk resumes: range `range_index` of the list, with `sectors_done` of it already
/// encoded. Plain data, carried by value between steps.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TrimPayloadResume {
    pub range_index: u32,
    pub sectors_done: SectorCount,
}

impl Default for TrimPayloadResume {
    fn default() -> Self {
        Self {
            range_index: 0,
            sectors_done: SectorCount::new(0),
        }
    }
}
const MaximumResumeBytes: usize = 256;
const _: () = assert!(size_of::<TrimPayloadResume>() <= MaximumResumeBytes);

/// One step: a full or final payload of `blocks` blocks with the resume point after it, or the end.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TrimPayloadStep {
    Submit {
        blocks: u16,
        next: TrimPayloadResume,
    },
    Finished,
}

/// The number of ranges in a lent list of records. None when the bytes are not whole records.
pub fn range_count(records: &[u8]) -> Option<u32> {
    if !records.len().is_multiple_of(TrimRangeRecordBytes) {
        return None;
    }
    u32::try_from(records.len() / TrimRangeRecordBytes).ok()
}

/// The range record at `index`. None when it is past the list.
pub fn range_at(records: &[u8], index: u32) -> Option<TrimRange> {
    let start = usize::try_from(index)
        .ok()?
        .checked_mul(TrimRangeRecordBytes)?;
    let record = records.get(start..start.checked_add(TrimRangeRecordBytes)?)?;
    let lba = read_u64(record, 0)?;
    let sectors = read_u64(record, RecordSectorsOffset)?;
    Some(TrimRange::new(lba, sectors))
}

fn read_u64(record: &[u8], offset: usize) -> Option<u64> {
    let end = offset.checked_add(RecordFieldBytes)?;
    Some(u64::from_le_bytes(
        record.get(offset..end)?.try_into().ok()?,
    ))
}

/// Blocks in one payload for a scratch of `scratch_bytes` under `identify_limit`. None when zero.
pub fn payload_blocks(scratch_bytes: usize, identify_limit: u16) -> Option<u16> {
    let blocks = u16::try_from(scratch_bytes / TrimPayloadBlockBytes)
        .unwrap_or(u16::MAX)
        .min(identify_limit);
    (blocks != 0).then_some(blocks)
}

/// Checks the whole list before any payload goes out: ranges ascend without overlap, and each one is
/// allowed. Returns the payload block count for the scratch. None if anything is refused.
pub fn plan_payloads(
    records: &[u8],
    partition: TrimRange,
    reserved_records: &[u8],
    scratch_bytes: usize,
    identify_limit: u16,
) -> Option<u16> {
    let blocks = payload_blocks(scratch_bytes, identify_limit)?;
    let count = range_count(records)?;
    let mut previous_end = LogicalBlockAddress::new(0);
    for index in 0..count {
        let range = range_at(records, index)?;
        if range.lba < previous_end || !range.allowed(partition, reserved_iter(reserved_records)) {
            return None;
        }
        previous_end = range.end()?;
    }
    Some(blocks)
}

/// The reserved list as optional ranges, for `TrimRange::allowed`.
fn reserved_iter(reserved_records: &[u8]) -> impl Iterator<Item = Option<TrimRange>> + '_ {
    let count = reserved_records.len() / TrimRangeRecordBytes;
    (0..count).map(move |index| {
        u32::try_from(index)
            .ok()
            .and_then(|index| range_at(reserved_records, index))
    })
}

/// The next payload. `scratch` is the whole caller scratch (its length is the scratch size). The
/// list must already have passed `plan_payloads`; any inconsistency is None.
pub fn next_payload(
    records: &[u8],
    resume: TrimPayloadResume,
    identify_limit: u16,
    scratch: &mut [u8],
) -> Option<TrimPayloadStep> {
    let blocks = payload_blocks(scratch.len(), identify_limit)?;
    let capacity = u32::from(blocks).checked_mul(TrimEntriesPerBlock)?;
    let count = range_count(records)?;
    let mut used: u32 = 0;
    let mut index = resume.range_index;
    let mut done = resume.sectors_done;
    while index < count {
        let range = range_at(records, index)?;
        let mut lba = range.lba.checked_add(done)?;
        let mut remaining = range.sectors.checked_sub(done)?;
        while remaining.get() > 0 {
            let sectors = SectorCount::new(remaining.get().min(TrimEntryMaxSectors));
            let entry = encode_entry(TrimRange { lba, sectors })?;
            let at = usize::try_from(used).ok()?.checked_mul(TrimEntryBytes)?;
            scratch
                .get_mut(at..at.checked_add(TrimEntryBytes)?)?
                .copy_from_slice(&entry);
            used += 1;
            lba = lba.checked_add(sectors)?;
            remaining = remaining.checked_sub(sectors)?;
            done = done.checked_add(sectors)?;
            if used == capacity {
                return Some(TrimPayloadStep::Submit {
                    blocks,
                    next: TrimPayloadResume {
                        range_index: index,
                        sectors_done: done,
                    },
                });
            }
        }
        index += 1;
        done = SectorCount::new(0);
    }
    if used == 0 {
        return Some(TrimPayloadStep::Finished);
    }
    let final_blocks = used.div_ceil(TrimEntriesPerBlock);
    let used_bytes = usize::try_from(used).ok()? * TrimEntryBytes;
    let block_bytes = usize::try_from(final_blocks).ok()? * TrimPayloadBlockBytes;
    scratch.get_mut(used_bytes..block_bytes)?.fill(0);
    Some(TrimPayloadStep::Submit {
        blocks: u16::try_from(final_blocks).ok()?,
        next: TrimPayloadResume {
            range_index: count,
            sectors_done: SectorCount::new(0),
        },
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn records(ranges: &[(u64, u64)]) -> Vec<u8> {
        let mut bytes = Vec::new();
        for &(lba, sectors) in ranges {
            bytes.extend_from_slice(&lba.to_le_bytes());
            bytes.extend_from_slice(&sectors.to_le_bytes());
        }
        bytes
    }

    /// Runs the plan to the end, returning each submitted block count and the bytes it carried.
    fn submits(ranges: &[(u64, u64)], scratch_bytes: usize, limit: u16) -> Vec<(u16, Vec<u8>)> {
        let partition = TrimRange::new(2048, 1 << 23);
        let list = records(ranges);
        let mut scratch = vec![0xaa; scratch_bytes];
        assert!(plan_payloads(&list, partition, &[], scratch_bytes, limit).is_some());
        let mut out = Vec::new();
        let mut resume = TrimPayloadResume::default();
        while let Some(step) = next_payload(&list, resume, limit, &mut scratch) {
            match step {
                TrimPayloadStep::Submit { blocks, next } => {
                    out.push((
                        blocks,
                        scratch[..usize::from(blocks) * TrimPayloadBlockBytes].to_vec(),
                    ));
                    resume = next;
                }
                TrimPayloadStep::Finished => break,
            }
        }
        out
    }

    #[test]
    fn one_range_is_one_partial_payload_with_zeroed_tail() {
        let payloads = submits(&[(2048, 8)], 512, 1);
        assert_eq!(payloads.len(), 1);
        assert_eq!(payloads[0].0, 1);
        assert_eq!(&payloads[0].1[..8], &[0, 8, 0, 0, 0, 0, 8, 0]);
        assert!(payloads[0].1[8..].iter().all(|&byte| byte == 0));
    }

    #[test]
    fn entries_past_one_block_go_out_as_separate_payloads() {
        // 64 entries fill one 512-byte block: 130 one-sector ranges need three payloads.
        let ranges: Vec<(u64, u64)> = (0..130).map(|index| (2048 + 2 * index, 1)).collect();
        let payloads = submits(&ranges, 512, 3);
        let blocks: Vec<u16> = payloads.iter().map(|(blocks, _)| *blocks).collect();
        assert_eq!(blocks, vec![1, 1, 1]);
    }

    #[test]
    fn a_long_range_splits_at_the_sector_limit() {
        // 4259840 sectors need 66 entries of at most 65535 sectors: one 2-block payload.
        let payloads = submits(&[(4096, 4_259_840)], 1024, 3);
        assert_eq!(payloads.len(), 1);
        assert_eq!(payloads[0].0, 2);
    }

    #[test]
    fn empty_list_submits_nothing_and_bad_scratch_is_refused() {
        assert!(submits(&[], 512, 1).is_empty());
        assert_eq!(payload_blocks(0, 4), None);
        assert_eq!(payload_blocks(1024, 0), None);
        assert_eq!(payload_blocks(1536, 9), Some(3));
        assert_eq!(
            payload_blocks(
                (usize::from(u16::MAX) + 1) * TrimPayloadBlockBytes,
                u16::MAX
            ),
            Some(u16::MAX)
        );
    }

    #[test]
    fn plan_refuses_overlap_order_and_out_of_partition() {
        let partition = TrimRange::new(2048, 1024);
        assert!(plan_payloads(&records(&[(2048, 8), (2056, 8)]), partition, &[], 512, 1).is_some());
        assert!(plan_payloads(&records(&[(2056, 8), (2048, 8)]), partition, &[], 512, 1).is_none());
        assert!(plan_payloads(&records(&[(2048, 8), (2052, 8)]), partition, &[], 512, 1).is_none());
        assert!(plan_payloads(&records(&[(4000, 8)]), partition, &[], 512, 1).is_none());
        assert!(plan_payloads(&[1, 2, 3], partition, &[], 512, 1).is_none());
    }
}
