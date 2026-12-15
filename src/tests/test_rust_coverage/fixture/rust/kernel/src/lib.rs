//! Kernel fixture: exports/ is exempt by the list, runtime has one listed function.
#![cfg_attr(target_os = "none", no_std)]

pub mod exports;
pub mod runtime;

pub fn twice(value: u32) -> u32 {
    coverage_fixture_shared::add_one(value) + value - 1
}

#[cfg(test)]
mod tests {
    #[test]
    fn twice_doubles() {
        assert_eq!(super::twice(3), 6);
    }
}
