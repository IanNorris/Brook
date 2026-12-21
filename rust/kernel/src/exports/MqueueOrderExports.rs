//! Value-state FFI for the POSIX message queue order table.
#![deny(unsafe_code)]

use crate::processes::interprocess_communication::MqueueOrder::{MqueueMessage, MqueueOrder};

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MqueuePushOutcome {
    pub order: MqueueOrder,
    pub slot: u32,
    pub succeeded: bool,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MqueuePopOutcome {
    pub order: MqueueOrder,
    pub message: MqueueMessage,
    pub succeeded: bool,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MqueueBytesOutcome {
    pub bytes: u32,
    pub succeeded: bool,
}

// SAFETY: only the attribute is unsafe, publishing this unique unmangled symbol. The function
// takes and returns plain values and retains no state or pointer.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_mqueue_order_push(
    mut order: MqueueOrder,
    length: u32,
    priority: u32,
) -> MqueuePushOutcome {
    let slot = order.push(length, priority);
    MqueuePushOutcome {
        order,
        slot: slot.unwrap_or(u32::MAX),
        succeeded: slot.is_some(),
    }
}

// SAFETY: only the attribute is unsafe, publishing this unique unmangled symbol. The function
// takes and returns plain values and retains no state or pointer.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_mqueue_order_pop(
    mut order: MqueueOrder,
) -> MqueuePopOutcome {
    let message = order.pop();
    MqueuePopOutcome {
        order,
        message: message.unwrap_or_default(),
        succeeded: message.is_some(),
    }
}

// SAFETY: only the attribute is unsafe, publishing this unique unmangled symbol. The function
// takes and returns plain values and retains no state or pointer.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_mqueue_order_bytes(
    order: MqueueOrder,
) -> MqueueBytesOutcome {
    let bytes = order.bytes();
    MqueueBytesOutcome {
        bytes: bytes.unwrap_or(0),
        succeeded: bytes.is_some(),
    }
}
