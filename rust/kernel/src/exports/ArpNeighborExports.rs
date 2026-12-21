//! C++ owns the table storage, lock and timing configuration. Each export
//! borrows the sealed state only for the call; no C++ callback runs in Rust.
#![deny(unsafe_code)]

use crate::networking::address_resolution::ArpNeighborTable::{
    ArpEntryView, ArpLookup, ArpNeighborState, ArpNeighborStats, ArpNeighborTiming, ArpShape,
    ArpTable,
};
use crate::networking::netlink::NetlinkRouteInterface::{HardwareAddressBytes, Ipv4Address};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use crate::runtime::ForeignStates::{ForeignStateBlock, ForeignStateView};
use brook_shared::units::Milliseconds::Milliseconds;

#[repr(C)]
pub struct ArpMacAddress {
    pub bytes: [u8; HardwareAddressBytes],
}

#[repr(C)]
pub struct ArpLookupMutation {
    pub lookup: ArpLookup,
    pub stats: ArpNeighborStats,
    pub accepted: bool,
}
#[repr(C)]
pub struct ArpBoolMutation {
    pub stats: ArpNeighborStats,
    pub succeeded: bool,
    pub accepted: bool,
}
#[repr(C)]
pub struct ArpPopMutation {
    pub length: u32,
    pub context: usize,
    pub stats: ArpNeighborStats,
    pub succeeded: bool,
    pub accepted: bool,
}
#[repr(C)]
pub struct ArpProbeMutation {
    pub ip: u32,
    pub stats: ArpNeighborStats,
    pub succeeded: bool,
    pub accepted: bool,
}
#[repr(C)]
pub struct ArpCounts {
    pub entries: u32,
    pub queued_frames: u32,
}
#[repr(C)]
pub struct ArpIteration {
    pub next_cursor: u32,
    pub entry: ArpEntryView,
    pub found: bool,
}

impl ArpLookupMutation {
    fn refused() -> Self {
        Self {
            lookup: ArpLookup::failed(),
            stats: ArpNeighborStats::default(),
            accepted: false,
        }
    }
}
impl ArpBoolMutation {
    fn refused() -> Self {
        Self {
            stats: ArpNeighborStats::default(),
            succeeded: false,
            accepted: false,
        }
    }
}
impl ArpPopMutation {
    fn refused() -> Self {
        Self {
            length: 0,
            context: 0,
            stats: ArpNeighborStats::default(),
            succeeded: false,
            accepted: false,
        }
    }
}
impl ArpProbeMutation {
    fn refused() -> Self {
        Self {
            ip: 0,
            stats: ArpNeighborStats::default(),
            succeeded: false,
            accepted: false,
        }
    }
}
impl ArpIteration {
    fn finished() -> Self {
        Self {
            next_cursor: 0,
            entry: ArpEntryView::empty(),
            found: false,
        }
    }
}

/// # Safety
/// Storage is the facade-owned exclusive, initialized or untouched zero
/// state block under the caller's lock, with the originally selected shape.
// SAFETY: the facade owns the block and serializes the borrow for this call.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Resolve
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_resolve(
    mut storage: ForeignStateBlock,
    selector: u8,
    ip: u32,
    now: Milliseconds,
    create: u8,
    timing: ArpNeighborTiming,
) -> ArpLookupMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpLookupMutation::refused();
    };
    // SAFETY: facade owns the zero-valid or tagged block exclusively under its lock.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Resolve
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut storage) }) else {
        return ArpLookupMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpLookupMutation::refused();
    }
    let lookup = table.resolve(
        shape,
        Ipv4Address::from_network_order_word(ip),
        now,
        create != 0,
        timing,
    );
    ArpLookupMutation {
        lookup,
        stats: table.stats(),
        accepted: true,
    }
}

/// # Safety
/// The facade lends its exclusive zero-valid or tagged table under the
/// caller's lock and lends a separate initialized frame range for reading.
// SAFETY: neither lent range is touched during the call; disjointness checked first.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ResolveOrQueue
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_queue(
    mut storage: ForeignStateBlock,
    selector: u8,
    ip: u32,
    now: Milliseconds,
    frame: ForeignBytes,
    context: usize,
    timing: ArpNeighborTiming,
) -> ArpLookupMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpLookupMutation::refused();
    };
    if ForeignBoundary::state_input_disjoint(&storage, &frame).is_err() {
        return ArpLookupMutation::refused();
    }
    // SAFETY: separate live state and frame allocations, caller serializes the table.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ResolveOrQueue
    let (Ok(table), Ok(bytes)) = (unsafe {
        (
            ForeignBoundary::exclusive_state::<ArpTable>(&mut storage),
            ForeignBoundary::readable_bytes(&frame),
        )
    }) else {
        return ArpLookupMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpLookupMutation::refused();
    }
    let lookup = table.resolve_or_queue(
        shape,
        Ipv4Address::from_network_order_word(ip),
        now,
        bytes,
        context,
        timing,
    );
    ArpLookupMutation {
        lookup,
        stats: table.stats(),
        accepted: true,
    }
}

/// # Safety
/// Storage is the facade-owned exclusive zero or tagged block under its lock.
// SAFETY: no other code uses the block while borrowed; MAC crosses by value.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Confirm
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_confirm(
    mut storage: ForeignStateBlock,
    selector: u8,
    ip: u32,
    now: Milliseconds,
    create: u8,
    mac: ArpMacAddress,
) -> ArpBoolMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpBoolMutation::refused();
    };
    // SAFETY: the facade exclusively owns this zero-valid or tagged block under the caller's lock.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Confirm
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut storage) }) else {
        return ArpBoolMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpBoolMutation::refused();
    }
    let succeeded = table.confirm(
        shape,
        Ipv4Address::from_network_order_word(ip),
        mac.bytes,
        now,
        create != 0,
    );
    ArpBoolMutation {
        stats: table.stats(),
        succeeded,
        accepted: true,
    }
}

/// # Safety
/// Storage is exclusive zero or tagged state under the caller's lock, and
/// output is a separate live writable range, possibly uninitialized.
// SAFETY: disjointness is checked before borrowing; output is write-only.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#PopReady
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_pop(
    mut storage: ForeignStateBlock,
    selector: u8,
    mut output: ForeignBytesMut,
) -> ArpPopMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpPopMutation::refused();
    };
    if ForeignBoundary::state_output_disjoint(&storage, &output).is_err() {
        return ArpPopMutation::refused();
    }
    // SAFETY: the facade owns the table exclusively and lends a separate writable output allocation.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#PopReady
    let (Ok(table), Ok(bytes)) = (unsafe {
        (
            ForeignBoundary::exclusive_state::<ArpTable>(&mut storage),
            ForeignBoundary::output_bytes(&mut output),
        )
    }) else {
        return ArpPopMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpPopMutation::refused();
    }
    match table.pop_ready(shape, bytes) {
        Some((length, context)) => ArpPopMutation {
            length,
            context,
            stats: table.stats(),
            succeeded: true,
            accepted: true,
        },
        None => ArpPopMutation {
            length: 0,
            context: 0,
            stats: table.stats(),
            succeeded: false,
            accepted: true,
        },
    }
}

/// # Safety
/// Storage is exclusive zero or tagged state under the caller's lock.
// SAFETY: all mutable state is lent by its owner for this call.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#NextProbe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_probe(
    mut storage: ForeignStateBlock,
    selector: u8,
    now: Milliseconds,
    timing: ArpNeighborTiming,
) -> ArpProbeMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpProbeMutation::refused();
    };
    // SAFETY: caller serializes all state access; zero or tag-checked typed state is live.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#NextProbe
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut storage) }) else {
        return ArpProbeMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpProbeMutation::refused();
    }
    match table.next_probe(shape, now, timing) {
        Some(ip) => ArpProbeMutation {
            ip: ip.network_order_word(),
            stats: table.stats(),
            succeeded: true,
            accepted: true,
        },
        None => ArpProbeMutation {
            ip: 0,
            stats: table.stats(),
            succeeded: false,
            accepted: true,
        },
    }
}

/// # Safety
/// Storage is exclusive zero or tagged state under the caller's lock.
// SAFETY: flush changes entries only; ownership and tag persist.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Flush
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_flush(
    mut storage: ForeignStateBlock,
    selector: u8,
) -> ArpBoolMutation {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpBoolMutation::refused();
    };
    // SAFETY: no other access until this exclusive borrow of the facade's block ends.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Flush
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut storage) }) else {
        return ArpBoolMutation::refused();
    };
    if !table.bind_shape(shape) {
        return ArpBoolMutation::refused();
    }
    table.flush(shape);
    ArpBoolMutation {
        stats: table.stats(),
        succeeded: true,
        accepted: true,
    }
}

/// # Safety
/// The zero or tagged block is live and not written during the shared borrow.
// SAFETY: the facade holds its caller's spinlock, keeping the view stable.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Has
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_has(
    storage: ForeignStateView,
    selector: u8,
    ip: u32,
) -> ArpNeighborState {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpNeighborState::Free;
    };
    // SAFETY: the const facade borrows its live block under the caller's lock, with no writer.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Has
    let Ok(table) = (unsafe { ForeignBoundary::shared_state::<ArpTable>(&storage) }) else {
        return ArpNeighborState::Free;
    };
    if !table.matches_shape(shape) {
        return ArpNeighborState::Free;
    }
    table.has(shape, Ipv4Address::from_network_order_word(ip))
}

/// # Safety
/// The zero or tagged block is live and not written during the shared borrow.
// SAFETY: the facade holds the serializing spinlock while reading counts.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ReadCounts
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_counts(
    storage: ForeignStateView,
    selector: u8,
) -> ArpCounts {
    let empty = ArpCounts {
        entries: 0,
        queued_frames: 0,
    };
    let Some(shape) = ArpShape::from_selector(selector) else {
        return empty;
    };
    // SAFETY: no writer accesses the facade-owned block while the shared view lives.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ReadCounts
    let Ok(table) = (unsafe { ForeignBoundary::shared_state::<ArpTable>(&storage) }) else {
        return empty;
    };
    if !table.matches_shape(shape) {
        return empty;
    }
    ArpCounts {
        entries: table.count(shape),
        queued_frames: table.queued_frames(shape),
    }
}

/// # Safety
/// The zero or tagged block is live and not written during this shared borrow.
// SAFETY: the facade calls once per view under its lock; the returned view is
// a value, so the C++ callable executes after the borrow ends.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ForEach
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_next_entry(
    storage: ForeignStateView,
    selector: u8,
    cursor: u32,
) -> ArpIteration {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return ArpIteration::finished();
    };
    // SAFETY: facade guarantees a stable view for this call and retains no borrowed value.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#ForEach
    let Ok(table) = (unsafe { ForeignBoundary::shared_state::<ArpTable>(&storage) }) else {
        return ArpIteration::finished();
    };
    if !table.matches_shape(shape) {
        return ArpIteration::finished();
    }
    match table.next_entry(shape, cursor) {
        Some((next_cursor, entry)) => ArpIteration {
            next_cursor,
            entry,
            found: true,
        },
        None => ArpIteration::finished(),
    }
}

#[cfg(not(target_os = "none"))]
/// # Safety
/// Host-only parity snapshot: a live shared state block and separate writable
/// output allocation. No writes to the state during the call.
// SAFETY: the host fixture owns these disjoint allocations and serializes calls.
// FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#SnapshotForTests
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_arp_table_snapshot(
    storage: ForeignStateView,
    selector: u8,
    mut output: ForeignBytesMut,
) -> bool {
    let Some(shape) = ArpShape::from_selector(selector) else {
        return false;
    };
    if ForeignBoundary::view_output_disjoint(&storage, &output).is_err() {
        return false;
    }
    // SAFETY: the host fixture owns the state and separate writable output for this call.
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#SnapshotForTests
    let (Ok(table), Ok(bytes)) = (unsafe {
        (
            ForeignBoundary::shared_state::<ArpTable>(&storage),
            ForeignBoundary::output_bytes(&mut output),
        )
    }) else {
        return false;
    };
    table.matches_shape(shape) && table.snapshot(shape, bytes)
}
