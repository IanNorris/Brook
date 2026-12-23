//! A run of device sectors that TRIM may discard, and the checks that admit it: inside the admitted
//! partition and clear of every reserved range. Rust twin of TrimRange, TrimRangeInside and
//! TrimRangeAllowed in src/kernel/src/ssd_trim_plan.h (task #48).
//! Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

use brook_shared::units::LogicalBlockAddress::LogicalBlockAddress;
use brook_shared::units::SectorCount::SectorCount;

/// LBA48 addresses are 48 bits wide: a range may not reach past this sector.
pub const TrimLbaLimit: u64 = 1 << 48;

/// The whole addressable device, the bounds a range is checked against before any partition.
pub const WholeDevice: TrimRange = TrimRange::new(0, TrimLbaLimit);

/// Absolute device sectors, the unit every TRIM range uses (512-byte sectors).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TrimRange {
    pub lba: LogicalBlockAddress,
    pub sectors: SectorCount,
}

impl TrimRange {
    pub const fn new(lba: u64, sectors: u64) -> Self {
        Self {
            lba: LogicalBlockAddress::new(lba),
            sectors: SectorCount::new(sectors),
        }
    }

    /// The first sector past the range, or None when the sum overflows.
    pub fn end(self) -> Option<LogicalBlockAddress> {
        self.lba.checked_add(self.sectors)
    }

    /// Whether the range is non-empty and wholly inside `bounds`. The bounds themselves must be
    /// non-empty and inside the LBA48 space.
    pub fn inside(self, bounds: TrimRange) -> bool {
        let (base, span) = (bounds.lba.get(), bounds.sectors.get());
        if span == 0 || base >= TrimLbaLimit || span > TrimLbaLimit - base {
            return false;
        }
        let (lba, sectors) = (self.lba.get(), self.sectors.get());
        if sectors == 0 || lba < base {
            return false;
        }
        let offset = lba - base;
        offset < span && sectors <= span - offset
    }

    /// Whether the range may be discarded: inside `partition` and clear of every reserved range.
    /// A reserved entry that is absent (None) or outside the device refuses the range, as does
    /// any overlap, so a corrupt exclusion list never admits a range.
    pub fn allowed<I>(self, partition: TrimRange, reserved: I) -> bool
    where
        I: IntoIterator<Item = Option<TrimRange>>,
    {
        if !self.inside(partition) {
            return false;
        }
        let (Some(own_end), lba) = (self.end(), self.lba) else {
            return false;
        };
        for exclusion in reserved {
            let Some(exclusion) = exclusion else {
                return false;
            };
            if !exclusion.inside(WholeDevice) {
                return false;
            }
            let (Some(excluded_end), excluded_lba) = (exclusion.end(), exclusion.lba) else {
                return false;
            };
            if lba < excluded_end && excluded_lba < own_end {
                return false;
            }
        }
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const Partition: TrimRange = TrimRange::new(2048, 1000);

    #[test]
    fn inside_accepts_whole_and_rejects_empty_wrapped_or_outside() {
        assert!(TrimRange::new(2048, 1000).inside(Partition));
        assert!(TrimRange::new(2999, 1).inside(Partition));
        assert!(!TrimRange::new(3047, 2).inside(Partition));
        assert!(TrimRange::new(2999, 2).inside(Partition));
        assert!(!TrimRange::new(2047, 1).inside(Partition));
        assert!(!TrimRange::new(2048, 0).inside(Partition));
        assert!(!TrimRange::new(u64::MAX, 2).inside(WholeDevice));
        assert!(!TrimRange::new(0, 1).inside(TrimRange::new(TrimLbaLimit, 1)));
        assert!(!TrimRange::new(0, 1).inside(TrimRange::new(0, TrimLbaLimit + 1)));
    }

    #[test]
    fn allowed_skips_reserved_and_refuses_overlap() {
        let reserved = [
            Some(TrimRange::new(2100, 8)),
            Some(TrimRange::new(2500, 16)),
        ];
        assert!(TrimRange::new(2108, 392).allowed(Partition, reserved));
        assert!(!TrimRange::new(2099, 2).allowed(Partition, reserved));
        assert!(!TrimRange::new(2499, 2).allowed(Partition, reserved));
        assert!(!TrimRange::new(2100, 1).allowed(Partition, [None]));
        assert!(
            !TrimRange::new(2100, 1).allowed(Partition, [Some(TrimRange::new(TrimLbaLimit, 1))])
        );
    }

    /// The last and the first reserved sector are both refused (moved from test_ssd_trim_plan).
    #[test]
    fn allowed_refuses_an_overlap_of_exactly_one_sector() {
        let reserved = [Some(TrimRange::new(2100, 8))];
        assert!(!TrimRange::new(2107, 1).allowed(Partition, reserved));
        assert!(!TrimRange::new(2099, 2).allowed(Partition, reserved));
        assert!(TrimRange::new(2108, 1).allowed(Partition, reserved));
        assert!(TrimRange::new(2099, 1).allowed(Partition, reserved));
    }
}
