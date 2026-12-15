//! Covered by tests: plain, generic (two instantiations), closure and method cases.
#![no_std]

pub fn add_one(value: u32) -> u32 {
    value + 1
}

pub fn identity<Value: Copy>(value: Value) -> Value {
    value
}

// The closure is never called (empty slice); it counts towards sum_plus_one.
pub fn sum_plus_one(values: &[u32]) -> u32 {
    values.iter().map(|value| value + 1).sum()
}

#[derive(Debug, Clone, PartialEq)]
pub struct Counter {
    pub count: u32,
}

impl Counter {
    pub fn doubled(&self) -> u32 {
        self.count * 2
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn add_one_adds_one() {
        assert_eq!(add_one(1), 2);
    }

    #[test]
    fn identity_returns_its_argument() {
        assert_eq!(identity(3u8), 3);
        assert_eq!(identity(4u16), 4);
    }

    #[test]
    fn sum_plus_one_of_empty_is_zero() {
        assert_eq!(sum_plus_one(&[]), 0);
    }

    #[test]
    fn doubled_doubles() {
        assert_eq!(Counter { count: 2 }.doubled(), 4);
    }
}
