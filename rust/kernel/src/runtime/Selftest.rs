//! The boot-time runtime self test behind `brook_rust_runtime_selftest`: proves
//! that Rust code linked into the kernel can allocate, grow and free through the
//! kernel heap (runtime/Allocator.rs) and write to the kernel log.

use alloc::vec::Vec;

use super::AbiProof::AbiVersion;

/// Bytes allocated first: small enough for any heap state at boot, large
/// enough to span more than one 64-byte heap granule.
const InitialSelftestBytes: usize = 256;
/// Total after growing, so the test also goes through krealloc.
const GrownSelftestBytes: usize = 4096;

/// What the self test found. Crosses to C++ as its `i32` value.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(i32)]
pub enum SelftestOutcome {
    Passed = 0,
    AllocationFailed = 1,
    ContentMismatch = 2,
}

/// Fills a fallibly allocated buffer, grows it, checks every byte survived
/// the move, then frees it. Never uses infallible allocation.
pub fn run_selftest() -> SelftestOutcome {
    let mut bytes: Vec<u8> = Vec::new();
    if bytes.try_reserve_exact(InitialSelftestBytes).is_err() {
        return SelftestOutcome::AllocationFailed;
    }
    bytes.extend((0..InitialSelftestBytes).map(pattern_byte));
    if bytes
        .try_reserve_exact(GrownSelftestBytes - bytes.len())
        .is_err()
    {
        return SelftestOutcome::AllocationFailed;
    }
    bytes.extend((InitialSelftestBytes..GrownSelftestBytes).map(pattern_byte));
    let intact = bytes
        .iter()
        .enumerate()
        .all(|(index, &byte)| byte == pattern_byte(index));
    drop(bytes);
    if !intact {
        return SelftestOutcome::ContentMismatch;
    }
    crate::klog!("rust: selftest ok abi={}\n", AbiVersion);
    SelftestOutcome::Passed
}

/// The pattern repeats with this prime period, which no power-of-two copy
/// stride or heap granule divides, so a shifted or truncated copy is caught.
const PatternPeriod: usize = 251;

/// A byte that differs between neighbours, so a shifted copy is caught.
fn pattern_byte(index: usize) -> u8 {
    (index % PatternPeriod) as u8
}

#[cfg(test)]
mod tests {
    use super::{SelftestOutcome, pattern_byte, run_selftest};

    #[test]
    fn selftest_passes_on_a_working_heap() {
        assert_eq!(run_selftest(), SelftestOutcome::Passed);
    }

    #[test]
    fn pattern_changes_between_neighbours() {
        assert_ne!(pattern_byte(0), pattern_byte(1));
        assert_eq!(pattern_byte(super::PatternPeriod), pattern_byte(0));
        assert_eq!(SelftestOutcome::ContentMismatch as i32, 2);
        assert_eq!(SelftestOutcome::AllocationFailed as i32, 1);
    }
}
