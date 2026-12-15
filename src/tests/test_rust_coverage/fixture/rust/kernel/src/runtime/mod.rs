//! One function exempt by name, one covered.
pub fn listed_untested() -> u32 {
    7
}

pub fn runtime_tested() -> u32 {
    1
}

#[cfg(test)]
mod tests {
    #[test]
    fn runtime_tested_is_one() {
        assert_eq!(super::runtime_tested(), 1);
    }
}
