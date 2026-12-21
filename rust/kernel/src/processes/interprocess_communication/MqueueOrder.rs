//! The fixed POSIX message queue's priority and slot order. The C++ queue owns payloads and
//! serializes each operation under its existing lock; Rust only returns the updated value state.
//! Concept: docs/os-concepts/ipc-arithmetic.md.
#![forbid(unsafe_code)]

pub const MqueueMaximumMessages: usize = 10;
const MaximumOrderBytes: usize = 256;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MqueueMessage {
    pub length: u32,
    pub priority: u32,
    pub slot: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MqueueOrder {
    pub count: u32,
    pub messages: [MqueueMessage; MqueueMaximumMessages],
}

const _: () = assert!(size_of::<MqueueOrder>() <= MaximumOrderBytes);

impl MqueueOrder {
    /// Active slots must be unique, in range and sorted by non-increasing priority. The
    /// inactive entries need not be zero: Pop deliberately preserves the C++ table tail.
    fn occupied_slots(&self) -> Option<u32> {
        let active = self.messages.get(..usize::try_from(self.count).ok()?)?;
        let mut occupied = 0u32;
        let mut priority = u32::MAX;
        for message in active {
            if message.slot >= MqueueMaximumMessages as u32 || message.priority > priority {
                return None;
            }
            let slot = 1u32 << message.slot;
            if occupied & slot != 0 {
                return None;
            }
            occupied |= slot;
            priority = message.priority;
        }
        Some(occupied)
    }

    /// Choose the lowest free slot and insert after all messages of the same priority.
    /// A refused operation leaves the entire order table unchanged.
    pub fn push(&mut self, length: u32, priority: u32) -> Option<u32> {
        let occupied = self.occupied_slots()?;
        let count = usize::try_from(self.count).ok()?;
        if count >= MqueueMaximumMessages {
            return None;
        }
        let slot = (!occupied).trailing_zeros();
        let mut index = count;
        while index > 0 {
            let previous = *self.messages.get(index - 1)?;
            if previous.priority >= priority {
                break;
            }
            *self.messages.get_mut(index)? = previous;
            index -= 1;
        }
        *self.messages.get_mut(index)? = MqueueMessage {
            length,
            priority,
            slot,
        };
        self.count = self.count.checked_add(1)?;
        Some(slot)
    }

    /// Remove the highest-priority message, retaining insertion order within each priority.
    pub fn pop(&mut self) -> Option<MqueueMessage> {
        self.occupied_slots()?;
        let remaining = self.count.checked_sub(1)?;
        let message = *self.messages.first()?;
        for index in 0..usize::try_from(remaining).ok()? {
            let next = *self.messages.get(index + 1)?;
            *self.messages.get_mut(index)? = next;
        }
        self.count = remaining;
        Some(message)
    }

    /// Byte count in the active table, wrapping exactly as the original unsigned sum.
    pub fn bytes(&self) -> Option<u32> {
        self.occupied_slots()?;
        let active = self.messages.get(..usize::try_from(self.count).ok()?)?;
        Some(
            active
                .iter()
                .fold(0u32, |bytes, message| bytes.wrapping_add(message.length)),
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn priority_fifo_and_lowest_slot_reuse() {
        let mut order = MqueueOrder::default();
        assert_eq!(order.push(2, 1), Some(0));
        assert_eq!(order.push(3, 10), Some(1));
        assert_eq!(order.push(4, 10), Some(2));
        assert_eq!(order.bytes(), Some(9));
        assert_eq!(
            order.pop(),
            Some(MqueueMessage {
                length: 3,
                priority: 10,
                slot: 1
            })
        );
        assert_eq!(order.push(8, 11), Some(1));
        assert_eq!(order.pop().map(|message| message.slot), Some(1));
        assert_eq!(order.pop().map(|message| message.slot), Some(2));
        assert_eq!(order.pop().map(|message| message.slot), Some(0));
        assert_eq!(order.bytes(), Some(0));
    }

    #[test]
    fn refused_full_and_empty_operations_preserve_state() {
        let mut order = MqueueOrder::default();
        let empty = order;
        assert_eq!(order.pop(), None);
        assert_eq!(order, empty);
        for i in 0..MqueueMaximumMessages as u32 {
            assert_eq!(order.push(i + 1, i), Some(i));
        }
        let full = order;
        assert_eq!(order.push(1, 100), None);
        assert_eq!(order, full);
        for i in (0..MqueueMaximumMessages as u32).rev() {
            assert_eq!(order.pop().map(|message| message.slot), Some(i));
        }
        assert_eq!(order.count, 0);
        assert_ne!(order.messages, empty.messages);
    }

    #[test]
    fn invalid_active_tables_are_refused_and_tail_is_ignored() {
        let mut order = MqueueOrder::default();
        assert_eq!(order.push(u32::MAX, 10), Some(0));
        assert_eq!(order.push(2, 9), Some(1));
        assert_eq!(order.bytes(), Some(1));
        let valid = order;
        order.messages[MqueueMaximumMessages - 1].slot = u32::MAX;
        assert_eq!(order.bytes(), Some(1));
        let mut duplicate = valid;
        duplicate.messages[1].slot = duplicate.messages[0].slot;
        let mut unordered = valid;
        unordered.messages[1].priority = 11;
        let mut bad_slot = valid;
        bad_slot.messages[0].slot = MqueueMaximumMessages as u32;
        for mut bad in [
            MqueueOrder { count: 11, ..valid },
            duplicate,
            unordered,
            bad_slot,
        ] {
            let before = bad;
            assert_eq!(bad.bytes(), None);
            assert_eq!(bad.pop(), None);
            assert_eq!(bad.push(1, 1), None);
            assert_eq!(bad, before);
        }
    }
}
