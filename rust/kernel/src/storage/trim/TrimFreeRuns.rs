//! Free runs of a bitmap pair: the blocks clear in both the on-disk and the cached bitmap, grouped
//! into maximal runs of at least `minimum_blocks`. Rust twin of TrimCountFree and
//! TrimVisitCommonFreeRuns in src/kernel/src/ssd_trim_plan.h (task #48). The walk is a step
//! function: each call returns the next run and the cursor to resume from, so the caller emits
//! each run itself.
//! Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

/// Bits in a bitmap byte.
const BitsPerByte: u32 = 8;

/// Where the walk stands: the next block to examine and the start of the run being built.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub struct FreeRunCursor {
    pub next_block: u32,
    pub run_start: u32,
}

const MaximumCursorBytes: usize = 256;
const _: () = assert!(size_of::<FreeRunCursor>() <= MaximumCursorBytes);

/// One step of the walk: a run to emit with the cursor after it, or the end of the bitmap.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FreeRunStep {
    Run {
        start: u32,
        count: u32,
        next: FreeRunCursor,
    },
    Finished,
}

/// Whether block `block` is allocated in `bitmap`. None when the bitmap is too short.
fn allocated(bitmap: &[u8], block: u32) -> Option<bool> {
    let byte = *bitmap.get(usize::try_from(block / BitsPerByte).ok()?)?;
    Some(byte & (1u8 << (block % BitsPerByte)) != 0)
}

/// Blocks clear in `bitmap`, among the first `blocks`. None when the bitmap is too short.
pub fn count_free(bitmap: &[u8], blocks: u32) -> Option<u32> {
    let mut free = 0u32;
    for block in 0..blocks {
        if !allocated(bitmap, block)? {
            free = free.checked_add(1)?;
        }
    }
    Some(free)
}

/// The next free run of at least `minimum_blocks` in the union of two bitmaps, from `cursor`.
/// None for a zero minimum or a bitmap too short for `blocks`.
pub fn next_free_run(
    disk: &[u8],
    memory: &[u8],
    blocks: u32,
    minimum_blocks: u32,
    cursor: FreeRunCursor,
) -> Option<FreeRunStep> {
    if minimum_blocks == 0 {
        return None;
    }
    let mut block = cursor.next_block;
    let mut start = cursor.run_start;
    while block < blocks {
        if allocated(disk, block)? || allocated(memory, block)? {
            let length = block.checked_sub(start)?;
            let next_start = block.checked_add(1)?;
            if length >= minimum_blocks {
                return Some(FreeRunStep::Run {
                    start,
                    count: length,
                    next: FreeRunCursor {
                        next_block: next_start,
                        run_start: next_start,
                    },
                });
            }
            start = next_start;
        }
        block += 1;
    }
    let tail = blocks.checked_sub(start)?;
    if tail < minimum_blocks {
        return Some(FreeRunStep::Finished);
    }
    Some(FreeRunStep::Run {
        start,
        count: tail,
        next: FreeRunCursor {
            next_block: blocks,
            run_start: blocks,
        },
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Walks every run the way the caller does, with the cursor carried between steps.
    fn runs(disk: &[u8], memory: &[u8], blocks: u32, minimum: u32) -> Vec<(u32, u32)> {
        let mut found = Vec::new();
        let mut cursor = FreeRunCursor::default();
        while let Some(step) = next_free_run(disk, memory, blocks, minimum, cursor) {
            match step {
                FreeRunStep::Run { start, count, next } => {
                    found.push((start, count));
                    cursor = next;
                }
                FreeRunStep::Finished => break,
            }
        }
        found
    }

    #[test]
    fn counts_clear_bits_only_within_the_range() {
        let bitmap = [0b0000_0101u8, 0b0000_0000];
        assert_eq!(count_free(&bitmap, 10), Some(8));
        assert_eq!(count_free(&bitmap, 3), Some(1));
        assert_eq!(count_free(&bitmap, 17), None);
    }

    #[test]
    fn walks_runs_at_least_the_minimum_and_skips_short_ones() {
        // Blocks 0 and 2 allocated in disk, block 5 in memory, of 10 blocks.
        let disk = [0b0000_0101u8, 0];
        let memory = [0u8, 0b0000_0000];
        let mut memory_used = memory;
        memory_used[0] = 0b0010_0000;
        assert_eq!(
            runs(&disk, &memory_used, 10, 1),
            vec![(1, 1), (3, 2), (6, 4)]
        );
        assert_eq!(runs(&disk, &memory_used, 10, 3), vec![(6, 4)]);
    }

    #[test]
    fn refuses_zero_minimum_and_short_bitmaps() {
        assert_eq!(
            next_free_run(&[0], &[0], 8, 0, FreeRunCursor::default()),
            None
        );
        assert_eq!(
            next_free_run(&[0], &[0], 9, 1, FreeRunCursor::default()),
            None
        );
    }
}
