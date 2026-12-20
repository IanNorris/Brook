//! The NETLINK_ROUTE reply policy: what Brook sends back for each request in a sendmsg, and the
//! plan-then-write entry points the exports use. A request batch must frame completely before any
//! reply is published; a reply that runs out of room reports ENOBUFS, never a truncated success.
//! Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

use super::NetlinkLoopbackSetup::check_loopback_setup;
use super::NetlinkMessageEncoder::{
    MeasuringSink, MessageEncoder, OutputSink, ReplyFraming, ReplySink,
};
use super::NetlinkMessageHeader::{
    MultipartFlag, RouteGetAddress, RouteGetLink, RouteGetRoute, RouteNewAddress, RouteNewLink,
    RouteNewRoute,
};
use super::NetlinkRouteInterface::RouteInterface;
use super::NetlinkRouteMessages::{
    MessageAddressing, RouteTables, encode_address, encode_link, encode_routes,
};
use super::NetlinkRouteRequest::{
    Ipv6Family, PacketFamily, RouteRequest, RouteRequestError, query_status, read_link_selector,
    read_request, same_name,
};

/// What `build` returns when the batch was answered.
pub(crate) const BuildSucceeded: i32 = 0;
/// ENOBUFS: the replies did not fit; nothing may be published.
pub(crate) const NoBufferSpace: i32 = -105;

/// Everything a request batch is answered from.
#[derive(Clone, Copy, Debug)]
pub struct RouteReplyContext<'input> {
    /// The requesting socket's port, copied into every reply.
    pub port: u32,
    pub interfaces: &'input [RouteInterface],
    /// The sender may set up its private namespace's loopback (CAP_NET_ADMIN over it).
    pub private_setup: bool,
}

/// One call on a reply, as the C++ RouteReply methods offered them.
#[derive(Clone, Copy, Debug)]
pub enum RouteReplyOperation<'input> {
    /// Answer a sendmsg's request batch.
    Build {
        requests: &'input [u8],
        context: RouteReplyContext<'input>,
    },
    /// One link message, for a notification; `change` is the changed-flags mask.
    Link {
        addressing: MessageAddressing,
        interface: RouteInterface,
        change: u32,
    },
    /// One address message, for a notification.
    Address {
        addressing: MessageAddressing,
        interface: RouteInterface,
    },
    /// An interface's route messages, for a notification.
    Routes {
        addressing: MessageAddressing,
        interface: RouteInterface,
        tables: RouteTables,
    },
}

/// The reply's state after an operation, and `build`'s status (0 for the other operations).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteReplyResult {
    pub framing: ReplyFraming,
    pub status: i32,
}

/// An operation already run once without output. [`write`](Self::write) runs it again into the
/// output, so it cannot fail half way.
#[derive(Clone, Copy, Debug)]
pub struct RouteReplyPlan<'input> {
    operation: RouteReplyOperation<'input>,
    start: ReplyFraming,
    capacity: u32,
    datagram_limit: u32,
    result: RouteReplyResult,
}

// Fable's review of task #50 permits a larger plan when it carries the by-value reply state.
// Retaining both the starting and resulting framing lets the write pass replay the exact operation.
const MaximumRouteReplyPlanBytes: usize = 512;
const _: () = assert!(size_of::<RouteReplyPlan<'static>>() <= MaximumRouteReplyPlanBytes);

impl RouteReplyPlan<'_> {
    pub fn result(&self) -> RouteReplyResult {
        self.result
    }

    /// Writes the planned bytes, unless the plan failed, in which case the output is left
    /// exactly as it was. Returns nothing: the write pass cannot fail once the plan has not.
    pub fn write(&self, output: &mut [MaybeUninit<u8>]) {
        if self.result.framing.has_failed() {
            return;
        }
        // Same operation, start and capacity as the plan pass, so the same bytes in the same
        // places: the encoder is deterministic and the sink does not change what it does.
        run_operation(
            &self.operation,
            MessageEncoder::new(
                self.start,
                self.capacity,
                self.datagram_limit,
                OutputSink::new(output),
            ),
        );
    }
}

/// Runs `operation` on a reply of `capacity` bytes that has reached `start`, without writing.
/// A `datagram_limit` of 0 means the default.
pub fn plan_route_reply(
    operation: RouteReplyOperation<'_>,
    start: ReplyFraming,
    capacity: u32,
    datagram_limit: u32,
) -> RouteReplyPlan<'_> {
    let encoder = MessageEncoder::new(start, capacity, datagram_limit, MeasuringSink);
    let result = run_operation(&operation, encoder);
    RouteReplyPlan {
        operation,
        start,
        capacity,
        datagram_limit,
        result,
    }
}

fn run_operation<Sink: ReplySink>(
    operation: &RouteReplyOperation<'_>,
    mut encoder: MessageEncoder<Sink>,
) -> RouteReplyResult {
    let mut status = BuildSucceeded;
    match operation {
        RouteReplyOperation::Build { requests, context } => {
            status = reply_to_batch(&mut encoder, requests, context);
        }
        RouteReplyOperation::Link {
            addressing,
            interface,
            change,
        } => encode_link(&mut encoder, *addressing, interface, *change),
        RouteReplyOperation::Address {
            addressing,
            interface,
        } => encode_address(&mut encoder, *addressing, interface),
        RouteReplyOperation::Routes {
            addressing,
            interface,
            tables,
        } => encode_routes(&mut encoder, *addressing, interface, *tables),
    }
    RouteReplyResult {
        framing: encoder.framing(),
        status,
    }
}

/// Answers every request in `requests`, in order: the C++ `build`. Stops with EINVAL at the
/// first message that does not frame, and with ENOBUFS once the replies stop fitting. Replies to
/// the requests before a framing error stay in the reply, as in the C++; the caller publishes
/// only on 0.
pub fn reply_to_batch<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    requests: &[u8],
    context: &RouteReplyContext<'_>,
) -> i32 {
    let invalid = RouteRequestError::InvalidRequest.error_number();
    let mut position = 0usize;
    while let Some(remaining) = requests.get(position..).filter(|rest| !rest.is_empty()) {
        let Some(request) = read_request(remaining) else {
            return invalid;
        };
        reply_to_request(encoder, &request, context);
        if encoder.has_failed() {
            return NoBufferSpace;
        }
        // Lengths fit in u32 and read_request bounded the message by `remaining`.
        let remaining_bytes = remaining.len() as u64;
        if u64::from(request.header.length) == remaining_bytes {
            return BuildSucceeded;
        }
        let step = request.aligned_length();
        if step > remaining_bytes {
            return invalid;
        }
        // step <= remaining.len(), so the new position stays inside `requests`.
        position += step as usize;
    }
    BuildSucceeded
}

/// One request: a loopback setup is acknowledged or refused; a query is answered, singly for a
/// link, or as a dump.
fn reply_to_request<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    request: &RouteRequest<'_>,
    context: &RouteReplyContext<'_>,
) {
    let header = &request.header;
    if header.message_type == RouteNewLink || header.message_type == RouteNewAddress {
        let code = match check_loopback_setup(header, request.payload, context.private_setup) {
            Ok(()) => 0,
            Err(error) => error.error_number(),
        };
        encoder.error_message(header, code, context.port);
        return;
    }
    if let Err(error) = query_status(request) {
        encoder.error_message(header, error.error_number(), context.port);
    } else if !header.is_dump() {
        reply_to_link_query(encoder, request, context);
    } else {
        reply_to_dump(encoder, request, context);
    }
}

/// A single RTM_GETLINK: the first interface whose index, or else name, matches; ENODEV when a
/// selector matched nothing, EINVAL when there was no selector.
fn reply_to_link_query<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    request: &RouteRequest<'_>,
    context: &RouteReplyContext<'_>,
) {
    let selector = read_link_selector(request.payload);
    let matches = |interface: &&RouteInterface| {
        if selector.selects_by_index() {
            // selects_by_index means index > 0, so the conversion is exact.
            interface.index == selector.index as u32
        } else {
            selector
                .name
                .is_some_and(|name| same_name(name, &interface.name))
        }
    };
    if let Some(interface) = context.interfaces.iter().find(matches) {
        let addressing = MessageAddressing {
            message_type: RouteNewLink,
            flags: 0,
            sequence: request.header.sequence,
            port: context.port,
        };
        encode_link(encoder, addressing, interface, 0);
        return;
    }
    let error = if selector.selects_by_index() || selector.name.is_some() {
        RouteRequestError::NoDevice
    } else {
        RouteRequestError::InvalidRequest
    };
    encoder.error_message(&request.header, error.error_number(), context.port);
}

/// A dump: every link, every IPv4 address, or every IPv4 route (main-table routes of all
/// interfaces, then their local-table routes), as multi-part messages ended by NLMSG_DONE. An
/// IPv6 or packet dump of addresses or routes is just the DONE.
fn reply_to_dump<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    request: &RouteRequest<'_>,
    context: &RouteReplyContext<'_>,
) {
    let family = request.family();
    let ipv4_routes = family != Ipv6Family && family != PacketFamily;
    let message_type = request.header.message_type;
    let multipart = |message_type| MessageAddressing {
        message_type,
        flags: MultipartFlag,
        sequence: request.header.sequence,
        port: context.port,
    };
    for interface in context.interfaces {
        if message_type == RouteGetLink {
            encode_link(encoder, multipart(RouteNewLink), interface, 0);
        } else if message_type == RouteGetAddress {
            if !interface.address.is_unspecified() && family != Ipv6Family {
                encode_address(encoder, multipart(RouteNewAddress), interface);
            }
        } else if ipv4_routes {
            let main = RouteTables {
                main: true,
                local: false,
            };
            encode_routes(encoder, multipart(RouteNewRoute), interface, main);
        }
    }
    if message_type == RouteGetRoute && ipv4_routes {
        let local = RouteTables {
            main: false,
            local: true,
        };
        for interface in context.interfaces {
            encode_routes(encoder, multipart(RouteNewRoute), interface, local);
        }
    }
    encoder.done_message(request.header.sequence, context.port);
}

#[cfg(test)]
mod tests {
    use super::super::NetlinkMessageEncoder::test_support::RecordingSink;
    use super::super::NetlinkMessageHeader::{
        DoneMessageType, ErrorMessageType, MessageHeader, MessageHeaderBytes,
    };
    use super::super::NetlinkRouteInterface::{Ipv4Address, LoopbackHardwareType};
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    fn named(text: &[u8]) -> [u8; 16] {
        let mut name = [0; 16];
        name[..text.len()].copy_from_slice(text);
        name
    }

    fn interfaces() -> [RouteInterface; 2] {
        [
            RouteInterface {
                index: 1,
                flags: 0x49,
                mtu: 65536,
                address: Ipv4Address::from_network_order_word(0x0100_007f),
                netmask: Ipv4Address::from_network_order_word(0xff),
                hardware_type: LoopbackHardwareType,
                name: named(b"lo"),
                ..RouteInterface::default()
            },
            RouteInterface {
                index: 2,
                flags: 0x10003,
                mtu: 1500,
                address: Ipv4Address::from_network_order_word(0x0f02_000a),
                netmask: Ipv4Address::from_network_order_word(0x00ff_ffff),
                gateway: Ipv4Address::from_network_order_word(0x0202_000a),
                hardware_type: 1,
                hardware_address: [1, 2, 3, 4, 5, 6],
                name: named(b"eth0"),
                operational_state: 6,
                dynamic: true,
            },
        ]
    }

    fn message(message_type: u16, flags: u16, sequence: u32, payload: &[u8]) -> Vec<u8> {
        let header = MessageHeader {
            length: (MessageHeaderBytes + payload.len()) as u32,
            message_type,
            flags,
            sequence,
            port: 777,
        };
        let mut bytes = header.to_bytes().to_vec();
        bytes.extend_from_slice(payload);
        bytes
    }

    fn aligned(mut batch: Vec<u8>, next: &[u8]) -> Vec<u8> {
        while !batch.len().is_multiple_of(4) {
            batch.push(0xee);
        }
        batch.extend_from_slice(next);
        batch
    }

    /// Runs a batch into a recording sink: (status, framing, bytes).
    fn run(
        batch: &[u8],
        capacity: u32,
        limit: u32,
        private_setup: bool,
    ) -> (i32, ReplyFraming, Vec<u8>) {
        let interfaces = interfaces();
        let context = RouteReplyContext {
            port: 12345,
            interfaces: &interfaces,
            private_setup,
        };
        let mut encoder = MessageEncoder::new(
            ReplyFraming::empty(),
            capacity,
            limit,
            RecordingSink::default(),
        );
        let status = reply_to_batch(&mut encoder, batch, &context);
        let framing = encoder.framing();
        (status, framing, encoder.into_sink().bytes)
    }

    fn types_of(bytes: &[u8]) -> Vec<(u16, u16, u32)> {
        let mut found = Vec::new();
        let mut at = 0;
        while at < bytes.len() {
            let header = MessageHeader::read(&bytes[at..]).unwrap_or_default();
            found.push((header.message_type, header.flags, header.length));
            if header.length == 0 {
                break;
            }
            at += header.length as usize;
        }
        found
    }

    fn error_code(bytes: &[u8]) -> i32 {
        i32::from_ne_bytes([bytes[16], bytes[17], bytes[18], bytes[19]])
    }

    #[test]
    fn link_dump_lists_every_link_then_done() {
        let (status, framing, bytes) = run(&message(RouteGetLink, 0x301, 5, &[0]), 8192, 0, false);
        assert_eq!(status, BuildSucceeded);
        let types: Vec<u16> = types_of(&bytes).iter().map(|found| found.0).collect();
        assert_eq!(types, [RouteNewLink, RouteNewLink, DoneMessageType]);
        assert_eq!(framing.size() as usize, bytes.len());
    }

    #[test]
    fn route_dump_puts_local_routes_after_main_routes() {
        let (_, _, bytes) = run(&message(RouteGetRoute, 0x301, 5, &[2]), 8192, 0, false);
        let tables: Vec<u8> = {
            let mut found = Vec::new();
            let mut at = 0;
            while at < bytes.len() {
                let header = MessageHeader::read(&bytes[at..]).unwrap_or_default();
                if header.message_type == RouteNewRoute {
                    found.push(bytes[at + 16 + 4]);
                }
                at += header.length as usize;
            }
            found
        };
        // eth0 default and subnet (main), then lo subnet, lo host, eth0 host (local).
        assert_eq!(tables, [254, 254, 255, 255, 255]);
    }

    #[test]
    fn ipv6_and_packet_dumps_are_just_done() {
        for family in [10, 17] {
            let (_, _, bytes) = run(&message(RouteGetRoute, 0x301, 5, &[family]), 8192, 0, false);
            assert_eq!(types_of(&bytes), [(DoneMessageType, MultipartFlag, 20)]);
        }
        let (_, _, bytes) = run(&message(RouteGetAddress, 0x301, 5, &[10]), 8192, 0, false);
        assert_eq!(types_of(&bytes), [(DoneMessageType, MultipartFlag, 20)]);
        // A packet-family address dump still lists IPv4 addresses, as the C++ did.
        let (_, _, bytes) = run(&message(RouteGetAddress, 0x301, 5, &[17]), 8192, 0, false);
        assert_eq!(types_of(&bytes).len(), 3);
    }

    #[test]
    fn single_link_query_selects_by_index_then_name() {
        let mut payload = vec![0u8; 16];
        payload[4] = 2;
        let (_, _, bytes) = run(&message(RouteGetLink, 1, 9, &payload), 8192, 0, false);
        assert_eq!(types_of(&bytes)[0].0, RouteNewLink);
        assert_eq!(bytes[20..24], 2u32.to_ne_bytes());
        payload[4] = 0;
        payload.extend_from_slice(&[7, 0, 3, 0, b'l', b'o', 0, 0]);
        let (_, _, bytes) = run(&message(RouteGetLink, 1, 9, &payload), 8192, 0, false);
        assert_eq!(bytes[20..24], 1u32.to_ne_bytes());
    }

    #[test]
    fn single_link_query_errors_name_the_reason() {
        let mut payload = vec![0u8; 16];
        payload[4] = 77;
        let (_, _, bytes) = run(&message(RouteGetLink, 1, 9, &payload), 8192, 0, false);
        assert_eq!(types_of(&bytes)[0].0, ErrorMessageType);
        assert_eq!(error_code(&bytes), -19);
        payload[4] = 0;
        let (_, _, bytes) = run(&message(RouteGetLink, 1, 9, &payload), 8192, 0, false);
        assert_eq!(error_code(&bytes), -22);
        payload.extend_from_slice(&[8, 0, 3, 0, b'x', 0, 0, 0]);
        let (_, _, bytes) = run(&message(RouteGetLink, 1, 9, &payload), 8192, 0, false);
        assert_eq!(error_code(&bytes), -19);
    }

    #[test]
    fn unsupported_queries_get_error_replies() {
        let (status, _, bytes) = run(&message(RouteGetRoute, 1, 9, &[2]), 8192, 0, false);
        assert_eq!(status, BuildSucceeded);
        assert_eq!(error_code(&bytes), -95);
        let (_, _, bytes) = run(&message(70, 1, 9, &[2]), 8192, 0, false);
        assert_eq!(error_code(&bytes), -95);
    }

    #[test]
    fn loopback_setup_is_acknowledged_only_when_permitted() {
        let mut link = Vec::new();
        for word in [0u32, 1, 1, 1] {
            link.extend_from_slice(&word.to_ne_bytes());
        }
        let request = message(RouteNewLink, 5, 42, &link);
        let (_, _, bytes) = run(&request, 8192, 0, true);
        assert_eq!(types_of(&bytes), [(ErrorMessageType, 0x100, 36)]);
        assert_eq!(error_code(&bytes), 0);
        let (_, _, bytes) = run(&request, 8192, 0, false);
        assert_eq!(error_code(&bytes), -95);
    }

    #[test]
    fn batches_are_answered_in_order_and_framing_errors_stop_them() {
        let first = message(RouteGetLink, 0x301, 1, &[0]);
        let second = message(RouteGetAddress, 0x301, 2, &[2]);
        let batch = aligned(first.clone(), &second);
        let (status, _, bytes) = run(&batch, 8192, 0, false);
        assert_eq!(status, BuildSucceeded);
        assert_eq!(types_of(&bytes).len(), 6);
        // A truncated second message: EINVAL, but the first reply stays.
        let (status, framing, _) = run(&batch[..batch.len() - 1], 8192, 0, false);
        assert_eq!(status, -22);
        assert!(!framing.has_failed());
        assert!(framing.size() > 0);
        // Trailing bytes shorter than the alignment padding are refused; exactly the padding ends
        // the batch.
        let mut short_padding = message(RouteGetLink, 0x301, 1, &[0, 0]);
        short_padding.push(0);
        assert_eq!(run(&short_padding, 8192, 0, false).0, -22);
        let mut full_padding = message(RouteGetLink, 0x301, 1, &[0, 0, 0]);
        full_padding.push(0);
        assert_eq!(run(&full_padding, 8192, 0, false).0, BuildSucceeded);
        // An empty batch is answered with nothing.
        assert_eq!(run(&[], 8192, 0, false).0, BuildSucceeded);
    }

    #[test]
    fn a_reply_that_does_not_fit_is_enobufs() {
        let (status, framing, _) = run(&message(RouteGetLink, 0x301, 5, &[0]), 100, 0, false);
        assert_eq!(status, NoBufferSpace);
        assert!(framing.has_failed());
        assert_eq!(framing.size(), 0);
    }

    #[test]
    fn plan_reports_the_same_result_the_write_pass_produces() {
        let interfaces = interfaces();
        let requests = message(RouteGetRoute, 0x301, 5, &[0]);
        let operation = RouteReplyOperation::Build {
            requests: &requests,
            context: RouteReplyContext {
                port: 1,
                interfaces: &interfaces,
                private_setup: false,
            },
        };
        let plan = plan_route_reply(operation, ReplyFraming::empty(), 4096, 64);
        let recorded = run_operation(
            &operation,
            MessageEncoder::new(ReplyFraming::empty(), 4096, 64, RecordingSink::default()),
        );
        assert_eq!(plan.result(), recorded);
        assert!(plan.result().framing.datagram_count() > 1);
        // Shape only: the bytes written are checked against the C++ by parity_netlink_route.
        let mut output = vec![MaybeUninit::<u8>::uninit(); 4096];
        plan.write(&mut output);
    }

    #[test]
    fn a_failed_plan_writes_nothing() {
        let addressing = MessageAddressing {
            message_type: RouteNewRoute,
            flags: 0,
            sequence: 0,
            port: 0,
        };
        let operation = RouteReplyOperation::Routes {
            addressing,
            interface: interfaces()[1],
            tables: RouteTables {
                main: true,
                local: true,
            },
        };
        let plan = plan_route_reply(operation, ReplyFraming::empty(), 40, 0);
        assert!(plan.result().framing.has_failed());
        assert_eq!(plan.result().status, BuildSucceeded);
        // Shape only: that a failed reply leaves the output untouched is checked through the
        // exports by test_netlink_route_boundary and parity_netlink_route.
        plan.write(&mut []);
    }

    #[test]
    fn link_and_address_operations_report_their_framing() {
        let addressing = MessageAddressing {
            message_type: RouteNewLink,
            flags: 0,
            sequence: 0,
            port: 0,
        };
        let link = RouteReplyOperation::Link {
            addressing,
            interface: interfaces()[0],
            change: u32::MAX,
        };
        let plan = plan_route_reply(link, ReplyFraming::empty(), 4096, 0);
        assert_eq!(plan.result().framing.datagram_count(), 1);
        let address = RouteReplyOperation::Address {
            addressing: MessageAddressing {
                message_type: RouteNewAddress,
                ..addressing
            },
            interface: interfaces()[1],
        };
        let resumed = plan_route_reply(address, plan.result().framing, 4096, 0);
        assert!(resumed.result().framing.size() > plan.result().framing.size());
    }
}
