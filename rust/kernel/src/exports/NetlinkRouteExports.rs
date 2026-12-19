//! Exports of Networking/Netlink (the NETLINK_ROUTE reply builder), for the C++ facade
//! src/kernel/src/rust_facade/NetlinkRoute.h.
//!
//! RouteReply was a stateful C++ class over a caller buffer. Its state (bytes used, the failed
//! flag, the datagram framing) is small and pointer-free, so it crosses by value both ways as
//! `RouteReplyProgress`: the facade keeps it as a plain member and hands it back on the next call,
//! and Rust checks it before trusting it. No state block and no stored pointer: the caller's
//! buffer is lent per call as `ForeignBytesMut` (docs/brook/unsafe-policy.md section 7, "Caller
//! buffers are never state"), and converted with `output_bytes`, so it may be uninitialized.
//! Each operation is planned first and written only when the plan did not fail, so a failed reply
//! leaves the buffer untouched (the C++ left a partial prefix nobody read).
//!
//! Interfaces cross by value as `RouteInterfaceRecord`: the C++ `InterfaceView` has a `bool` and
//! tail padding, so it is never lent as bytes. A refused call (a buffer the boundary refuses, a
//! request batch overlapping the reply, more interfaces than `RouteReplyMaximumInterfaces`, or
//! progress this module could not have produced) returns a failed reply, which publishes nothing.
#![deny(unsafe_code)]

use crate::networking::netlink::NetlinkMessageEncoder::{ReplyFraming, RouteMaximumDatagrams};
use crate::networking::netlink::NetlinkRouteInterface::{
    HardwareAddressBytes, InterfaceNameBytes, Ipv4Address, RouteInterface,
};
use crate::networking::netlink::NetlinkRouteMessages::{MessageAddressing, RouteTables};
use crate::networking::netlink::NetlinkRouteReply::{
    NoBufferSpace, RouteReplyContext, RouteReplyOperation, plan_route_reply,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

/// The most interfaces one build answers from. Every caller passes at most `NET_MAX_IFS + 1`
/// views (four registered interfaces and lo; syscall_netlink.inc, syscall_socket.cpp), into
/// arrays of 5.
pub const RouteReplyMaximumInterfaces: usize = 8;

/// A reply's state between calls. All zero is the empty reply. Only values an export returned
/// may be handed back.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteReplyProgress {
    pub used: u32,
    pub open_datagram_start: u32,
    pub completed_datagrams: u32,
    /// Entries from `completed_datagrams` on are zero.
    pub completed_starts: [u32; RouteMaximumDatagrams],
    /// Nonzero once the reply failed; a byte, since it also comes back from C++.
    pub failed: u8,
}

/// One interface, as the C++ `InterfaceView` holds it (addresses are network-order words).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteInterfaceRecord {
    pub index: u32,
    pub flags: u32,
    pub mtu: u32,
    pub address: u32,
    pub netmask: u32,
    pub gateway: u32,
    pub hardware_type: u16,
    pub hardware_address: [u8; HardwareAddressBytes],
    pub name: [u8; InterfaceNameBytes],
    pub operational_state: u8,
    /// Nonzero when the address came from DHCP.
    pub dynamic: u8,
}

/// The interfaces a build answers from: the first `count` records.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteInterfaceList {
    pub records: [RouteInterfaceRecord; RouteReplyMaximumInterfaces],
    pub count: u32,
}

/// The header fields of a notification message.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteMessageAddressing {
    pub message_type: u16,
    pub flags: u16,
    pub sequence: u32,
    pub port: u32,
}

/// `build`'s result: the reply's progress and the C++ `build` return value, last.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteReplyBuildOutcome {
    pub progress: RouteReplyProgress,
    pub status: i32,
}

/// `progress` as framing, or None when this module could not have produced it for a reply of
/// `capacity` bytes.
fn framing_from(progress: &RouteReplyProgress, capacity: u32) -> Option<ReplyFraming> {
    ReplyFraming::resume(
        progress.used,
        progress.failed != 0,
        progress.open_datagram_start,
        progress.completed_datagrams,
        &progress.completed_starts,
        capacity,
    )
    .ok()
}

fn progress_from(framing: &ReplyFraming) -> RouteReplyProgress {
    RouteReplyProgress {
        used: framing.used(),
        open_datagram_start: framing.open_datagram_start(),
        // At most RouteMaximumDatagrams, so it fits.
        completed_datagrams: framing.completed_datagrams() as u32,
        completed_starts: *framing.completed_starts(),
        failed: u8::from(framing.has_failed()),
    }
}

/// What a refused call returns: the reply failed, as it was otherwise, or empty and failed when
/// the progress itself was refused.
fn refused(progress: &RouteReplyProgress) -> RouteReplyProgress {
    let failed = RouteReplyProgress {
        failed: 1,
        ..*progress
    };
    if framing_from(&failed, u32::MAX).is_some() {
        failed
    } else {
        RouteReplyProgress {
            failed: 1,
            ..progress_from(&ReplyFraming::empty())
        }
    }
}

fn interface_from(record: &RouteInterfaceRecord) -> RouteInterface {
    RouteInterface {
        index: record.index,
        flags: record.flags,
        mtu: record.mtu,
        address: Ipv4Address::from_network_order_word(record.address),
        netmask: Ipv4Address::from_network_order_word(record.netmask),
        gateway: Ipv4Address::from_network_order_word(record.gateway),
        hardware_type: record.hardware_type,
        hardware_address: record.hardware_address,
        name: record.name,
        operational_state: record.operational_state,
        dynamic: record.dynamic != 0,
    }
}

fn addressing_from(addressing: &RouteMessageAddressing) -> MessageAddressing {
    MessageAddressing {
        message_type: addressing.message_type,
        flags: addressing.flags,
        sequence: addressing.sequence,
        port: addressing.port,
    }
}

/// Plans `operation` on the reply in `output` and writes it unless it failed; the shared tail of
/// every pointer export, after the boundary conversion. None when the progress or the output's
/// length is refused.
fn plan_and_write(
    operation: RouteReplyOperation<'_>,
    progress: &RouteReplyProgress,
    output: &mut [core::mem::MaybeUninit<u8>],
    datagram_limit: u32,
) -> Option<(RouteReplyProgress, i32)> {
    let capacity = u32::try_from(output.len()).ok()?;
    let start = framing_from(progress, capacity)?;
    let plan = plan_route_reply(operation, start, capacity, datagram_limit);
    plan.write(output);
    let result = plan.result();
    Some((progress_from(&result.framing), result.status))
}

/// Answers the NETLINK_ROUTE request batch in `requests` into the reply in `output`, continuing
/// from `progress`; the C++ `RouteReply::build`. `private_setup` is a byte (nonzero: the sender
/// may set up its namespace's loopback). A zero `datagram_limit` means the default.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if non-null, it points into one live allocation valid for writes of `output.length`
/// bytes (they need not be initialized), and nothing else reads or writes them until this
/// function returns. `requests` satisfies the `ForeignBytes` contract: if non-null, readable for
/// its length of initialized bytes in one allocation, and not written until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the reply buffer with the capacity it was constructed with (the
// constructor and the lending helper are named after it) and the request batch with the caller's
// length, and the caller owns both for the call.
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#build
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_netlink_route_build(
    progress: RouteReplyProgress,
    mut output: ForeignBytesMut,
    datagram_limit: u32,
    requests: ForeignBytes,
    port: u32,
    interfaces: RouteInterfaceList,
    private_setup: u8,
) -> RouteReplyBuildOutcome {
    let refusal = RouteReplyBuildOutcome {
        progress: refused(&progress),
        status: NoBufferSpace,
    };
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&requests, &output).is_err() {
        return refusal;
    }
    let Some(records) = usize::try_from(interfaces.count)
        .ok()
        .and_then(|count| interfaces.records.get(..count))
    else {
        return refusal;
    };
    let mut decoded = [RouteInterface::default(); RouteReplyMaximumInterfaces];
    for (target, record) in decoded.iter_mut().zip(records) {
        *target = interface_from(record);
    }
    let interfaces = decoded.get(..records.len()).unwrap_or_default();
    // SAFETY: the conversions are sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for
    //   the call, and `requests` is readable initialized bytes nobody writes: this function's
    //   # Safety contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the reply buffer need not be initialized;
    // - the request batch does not overlap the reply: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - both slices borrow by-value parameters, so neither outlives this call.
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#build
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
    let (Ok(output), Ok(requests)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&requests),
        )
    }) else {
        return refusal;
    };
    let operation = RouteReplyOperation::Build {
        requests,
        context: RouteReplyContext {
            port,
            interfaces,
            private_setup: private_setup != 0,
        },
    };
    match plan_and_write(operation, &progress, output, datagram_limit) {
        Some((progress, status)) => RouteReplyBuildOutcome { progress, status },
        None => refusal,
    }
}

/// Appends one RTM_NEWLINK or RTM_DELLINK for `interface` to the reply in `output`; the C++
/// `RouteReply::link`. `change` is the changed-flags mask.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if non-null, it points into one live allocation valid for writes of `output.length`
/// bytes (they need not be initialized), and nothing else reads or writes them until this
/// function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the reply buffer with the capacity it was constructed with (the
// constructor and the lending helper are named after it).
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#link
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_netlink_route_link(
    progress: RouteReplyProgress,
    mut output: ForeignBytesMut,
    datagram_limit: u32,
    addressing: RouteMessageAddressing,
    interface: RouteInterfaceRecord,
    change: u32,
) -> RouteReplyProgress {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for
    //   the call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the reply buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by
    //   output_bytes, not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#link
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
    let Ok(output) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(&progress);
    };
    let operation = RouteReplyOperation::Link {
        addressing: addressing_from(&addressing),
        interface: interface_from(&interface),
        change,
    };
    plan_and_write(operation, &progress, output, datagram_limit)
        .map_or_else(|| refused(&progress), |(progress, _)| progress)
}

/// Appends one RTM_NEWADDR or RTM_DELADDR for `interface` to the reply in `output`; the C++
/// `RouteReply::address`.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if non-null, it points into one live allocation valid for writes of `output.length`
/// bytes (they need not be initialized), and nothing else reads or writes them until this
/// function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the reply buffer with the capacity it was constructed with (the
// constructor and the lending helper are named after it).
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#address
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_netlink_route_address(
    progress: RouteReplyProgress,
    mut output: ForeignBytesMut,
    datagram_limit: u32,
    addressing: RouteMessageAddressing,
    interface: RouteInterfaceRecord,
) -> RouteReplyProgress {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for
    //   the call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the reply buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by
    //   output_bytes, not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#address
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
    let Ok(output) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(&progress);
    };
    let operation = RouteReplyOperation::Address {
        addressing: addressing_from(&addressing),
        interface: interface_from(&interface),
    };
    plan_and_write(operation, &progress, output, datagram_limit)
        .map_or_else(|| refused(&progress), |(progress, _)| progress)
}

/// Appends `interface`'s IPv4 route messages to the reply in `output`; the C++
/// `RouteReply::routes`. `main_table` and `local_table` are bytes (nonzero: include it).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if non-null, it points into one live allocation valid for writes of `output.length`
/// bytes (they need not be initialized), and nothing else reads or writes them until this
/// function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the reply buffer with the capacity it was constructed with (the
// constructor and the lending helper are named after it).
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#routes
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
// FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_networking_netlink_route_routes(
    progress: RouteReplyProgress,
    mut output: ForeignBytesMut,
    datagram_limit: u32,
    addressing: RouteMessageAddressing,
    interface: RouteInterfaceRecord,
    main_table: u8,
    local_table: u8,
) -> RouteReplyProgress {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for
    //   the call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the reply buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by
    //   output_bytes, not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#routes
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#output
    // FACADE: src/kernel/src/rust_facade/NetlinkRoute.h#RouteReply
    let Ok(output) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(&progress);
    };
    let operation = RouteReplyOperation::Routes {
        addressing: addressing_from(&addressing),
        interface: interface_from(&interface),
        tables: RouteTables {
            main: main_table != 0,
            local: local_table != 0,
        },
    };
    plan_and_write(operation, &progress, output, datagram_limit)
        .map_or_else(|| refused(&progress), |(progress, _)| progress)
}

/// Framing for the accessors: they never see the capacity, so only the order of the offsets is
/// checked. Refused progress reads as a failed, empty reply.
fn framing_for_reading(progress: &RouteReplyProgress) -> ReplyFraming {
    framing_from(progress, u32::MAX).unwrap_or_else(|| {
        let failed = RouteReplyProgress {
            failed: 1,
            ..progress_from(&ReplyFraming::empty())
        };
        framing_from(&failed, u32::MAX).unwrap_or_default()
    })
}

/// Bytes to publish (0 once failed); the C++ `RouteReply::size`.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain values, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_networking_netlink_route_size(progress: RouteReplyProgress) -> u32 {
    framing_for_reading(&progress).size()
}

/// Whether the reply has not failed; the C++ `RouteReply::ok`.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain values, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_networking_netlink_route_succeeded(
    progress: RouteReplyProgress,
) -> bool {
    !framing_for_reading(&progress).has_failed()
}

/// Datagrams to publish; the C++ `RouteReply::datagramCount`.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain values, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_networking_netlink_route_datagram_count(
    progress: RouteReplyProgress,
) -> u32 {
    framing_for_reading(&progress).datagram_count()
}

/// Start of datagram `index` (the end of the reply past the last); the C++
/// `RouteReply::datagramOffset`.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain values, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_networking_netlink_route_datagram_offset(
    progress: RouteReplyProgress,
    index: u32,
) -> u32 {
    framing_for_reading(&progress).datagram_offset(index)
}

/// A netmask's prefix length (its set bits); the C++ `RouteReply::prefixLength`.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain integers, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_networking_netlink_route_prefix_length(netmask: u32) -> u8 {
    Ipv4Address::from_network_order_word(netmask).prefix_length()
}

#[cfg(test)]
mod tests {
    use super::*;

    const Empty: RouteReplyProgress = RouteReplyProgress {
        used: 0,
        open_datagram_start: 0,
        completed_datagrams: 0,
        completed_starts: [0; RouteMaximumDatagrams],
        failed: 0,
    };

    #[test]
    fn progress_round_trips_through_framing() {
        let mut starts = [0; RouteMaximumDatagrams];
        starts[0] = 0;
        let progress = RouteReplyProgress {
            used: 90,
            open_datagram_start: 40,
            completed_datagrams: 1,
            completed_starts: starts,
            failed: 0,
        };
        let framing = framing_from(&progress, 100).unwrap_or_default();
        assert_eq!(progress_from(&framing), progress);
        assert_eq!(framing_from(&progress, 89), None);
        assert_eq!(progress_from(&ReplyFraming::empty()), Empty);
    }

    #[test]
    fn refused_marks_the_reply_failed() {
        let failed = refused(&Empty);
        assert_eq!(failed.failed, 1);
        assert_eq!(failed.used, 0);
        let impossible = RouteReplyProgress {
            completed_datagrams: 99,
            used: 7,
            ..Empty
        };
        assert_eq!(
            refused(&impossible),
            RouteReplyProgress { failed: 1, ..Empty }
        );
    }

    #[test]
    fn interface_from_decodes_every_field() {
        let record = RouteInterfaceRecord {
            index: 2,
            flags: 3,
            mtu: 1500,
            address: 10,
            netmask: 11,
            gateway: 12,
            hardware_type: 1,
            hardware_address: [1, 2, 3, 4, 5, 6],
            name: *b"eth0\0\0\0\0\0\0\0\0\0\0\0\0",
            operational_state: 6,
            dynamic: 2,
        };
        let interface = interface_from(&record);
        assert_eq!(interface.index, 2);
        assert_eq!(interface.flags, 3);
        assert_eq!(interface.mtu, 1500);
        assert_eq!(interface.address.network_order_word(), 10);
        assert_eq!(interface.netmask.network_order_word(), 11);
        assert_eq!(interface.gateway.network_order_word(), 12);
        assert_eq!(interface.hardware_address, [1, 2, 3, 4, 5, 6]);
        assert_eq!(interface.name, record.name);
        assert_eq!(interface.operational_state, 6);
        assert!(interface.dynamic);
        assert!(
            !interface_from(&RouteInterfaceRecord {
                dynamic: 0,
                ..record
            })
            .dynamic
        );
    }

    #[test]
    fn addressing_from_copies_every_field() {
        let addressing = addressing_from(&RouteMessageAddressing {
            message_type: 24,
            flags: 2,
            sequence: 3,
            port: 4,
        });
        assert_eq!(
            addressing,
            MessageAddressing {
                message_type: 24,
                flags: 2,
                sequence: 3,
                port: 4
            }
        );
    }

    #[test]
    fn accessors_follow_the_progress() {
        let progress = RouteReplyProgress { used: 64, ..Empty };
        assert_eq!(brook_rust_networking_netlink_route_size(progress), 64);
        assert!(brook_rust_networking_netlink_route_succeeded(progress));
        assert_eq!(
            brook_rust_networking_netlink_route_datagram_count(progress),
            1
        );
        assert_eq!(
            brook_rust_networking_netlink_route_datagram_offset(progress, 0),
            0
        );
        assert_eq!(
            brook_rust_networking_netlink_route_datagram_offset(progress, 1),
            64
        );
        let failed = RouteReplyProgress {
            failed: 1,
            ..progress
        };
        assert_eq!(brook_rust_networking_netlink_route_size(failed), 0);
        assert!(!brook_rust_networking_netlink_route_succeeded(failed));
        assert_eq!(
            brook_rust_networking_netlink_route_datagram_count(failed),
            0
        );
        // Refused progress reads as failed and empty.
        let impossible = RouteReplyProgress {
            open_datagram_start: 65,
            ..progress
        };
        assert!(!brook_rust_networking_netlink_route_succeeded(impossible));
        assert_eq!(
            brook_rust_networking_netlink_route_datagram_offset(impossible, 1),
            0
        );
        assert_eq!(
            brook_rust_networking_netlink_route_prefix_length(0x00ff_ffff),
            24
        );
    }
}
