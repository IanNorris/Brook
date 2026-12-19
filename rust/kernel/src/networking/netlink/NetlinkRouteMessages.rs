//! The NETLINK_ROUTE messages describing one interface: its link (RTM_NEWLINK), its IPv4
//! address (RTM_NEWADDR) and its IPv4 routes (RTM_NEWROUTE), with the attributes glibc
//! getifaddrs, iproute2 and Chromium's AddressTrackerLinux read. Replies to requests and the
//! multicast notifications both use them. Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use super::NetlinkMessageEncoder::{MessageEncoder, ReplySink};
use super::NetlinkRouteInterface::{HardwareAddressBytes, Ipv4Address, RouteInterface};
use super::NetlinkWireFields::WireRecordBuilder;

/// AF_INET.
pub(crate) const Ipv4Family: u8 = 2;

// IFLA_* link attributes (linux/if_link.h).
const LinkAttributeAddress: u16 = 1;
const LinkAttributeBroadcast: u16 = 2;
pub(crate) const LinkAttributeInterfaceName: u16 = 3;
const LinkAttributeMtu: u16 = 4;
const LinkAttributeQueueDiscipline: u16 = 6;
const LinkAttributeTransmitQueueLength: u16 = 13;
const LinkAttributeOperationalState: u16 = 16;
const LinkAttributeLinkMode: u16 = 17;
const LinkAttributeGroup: u16 = 27;
const LinkAttributePromiscuity: u16 = 30;
const LinkAttributeTransmitQueues: u16 = 31;
const LinkAttributeReceiveQueues: u16 = 32;
const LinkAttributeCarrier: u16 = 33;

// Fixed link attribute values: what a simple Linux link with one queue reports.
const TransmitQueueLength: u32 = 1000;
/// IF_LINK_MODE_DEFAULT.
const DefaultLinkMode: u8 = 0;
const DefaultLinkGroup: u32 = 0;
const NotPromiscuous: u32 = 0;
const SingleQueue: u32 = 1;
/// Loopback has no queue discipline; other links report the Linux default.
const LoopbackQueueDiscipline: &[u8] = b"noqueue\0";
const DefaultQueueDiscipline: &[u8] = b"pfifo_fast\0";
const BroadcastHardwareAddress: [u8; HardwareAddressBytes] = [0xff; HardwareAddressBytes];
const NoHardwareAddress: [u8; HardwareAddressBytes] = [0; HardwareAddressBytes];

// IFA_* address attributes (linux/if_addr.h).
const AddressAttributeAddress: u16 = 1;
const AddressAttributeLocal: u16 = 2;
const AddressAttributeLabel: u16 = 3;
const AddressAttributeBroadcast: u16 = 4;
const AddressAttributeCacheInformation: u16 = 6;
const AddressAttributeFlags: u16 = 8;
/// IFA_F_PERMANENT: a statically configured address; DHCP addresses leave it clear.
const PermanentAddressFlag: u8 = 0x80;
/// IFA_CACHEINFO lifetime for an address that never expires.
const ForeverLifetime: u32 = u32::MAX;

// RTA_* route attributes (linux/rtnetlink.h).
const RouteAttributeDestination: u16 = 1;
const RouteAttributeOutputInterface: u16 = 4;
const RouteAttributeGateway: u16 = 5;
const RouteAttributePreferredSource: u16 = 7;
const RouteAttributeTable: u16 = 15;

/// A host route covers exactly one address.
const HostPrefixLength: u8 = 32;

/// Bytes of `ifinfomsg`, `ifaddrmsg`, `rtmsg` and `ifa_cacheinfo`.
const LinkInformationBytes: usize = 16;
const AddressInformationBytes: usize = 8;
const RouteInformationBytes: usize = 12;
const CacheInformationBytes: usize = 16;

/// RT_SCOPE_*: how far a route or address reaches.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum RouteScope {
    Universe = 0,
    Link = 253,
    Host = 254,
}

/// RT_TABLE_*.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum RouteTable {
    Main = 254,
    Local = 255,
}

/// RTN_*: the route type.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum RouteKind {
    Unicast = 1,
    Local = 2,
}

/// RTPROT_*: who installed the route.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum RouteProtocol {
    Kernel = 2,
    Static = 4,
    Dhcp = 16,
}

/// The header fields the caller chooses for each message.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MessageAddressing {
    pub message_type: u16,
    pub flags: u16,
    pub sequence: u32,
    pub port: u32,
}

/// Which routing tables a routes message set covers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteTables {
    /// The default route and the connected subnet.
    pub main: bool,
    /// The local and subnet routes Linux keeps for the interface's own addresses.
    pub local: bool,
}

/// One IPv4 route of an interface.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct RouteEntry {
    destination: Ipv4Address,
    prefix_length: u8,
    gateway: Ipv4Address,
    table: RouteTable,
    kind: RouteKind,
    scope: RouteScope,
    protocol: RouteProtocol,
}

/// RTM_NEWLINK or RTM_DELLINK for `interface`; `change` is the mask of flags that changed.
pub fn encode_link<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    addressing: MessageAddressing,
    interface: &RouteInterface,
    change: u32,
) {
    /// ifi_family: links have no address family.
    const UnspecifiedFamily: u8 = 0;
    /// The padding byte after ifi_family.
    const Padding: u8 = 0;
    let start = encoder.begin_message(
        addressing.message_type,
        addressing.flags,
        addressing.sequence,
        addressing.port,
    );
    let information = WireRecordBuilder::<LinkInformationBytes>::new()
        .u8(UnspecifiedFamily)
        .u8(Padding)
        .u16(interface.hardware_type)
        // ifi_index is signed on the wire; the bits are the same.
        .u32(interface.index)
        .u32(interface.flags)
        .u32(change)
        .build();
    encoder.append(&information);
    encoder.append_attribute(LinkAttributeInterfaceName, interface.name_attribute());
    encoder.append_attribute_u32(LinkAttributeTransmitQueueLength, TransmitQueueLength);
    encoder.append_attribute_u8(LinkAttributeOperationalState, interface.operational_state);
    encoder.append_attribute_u8(LinkAttributeLinkMode, DefaultLinkMode);
    encoder.append_attribute_u32(LinkAttributeMtu, interface.mtu);
    encoder.append_attribute_u32(LinkAttributeGroup, DefaultLinkGroup);
    encoder.append_attribute_u32(LinkAttributePromiscuity, NotPromiscuous);
    encoder.append_attribute_u32(LinkAttributeTransmitQueues, SingleQueue);
    encoder.append_attribute_u32(LinkAttributeReceiveQueues, SingleQueue);
    encoder.append_attribute_u8(LinkAttributeCarrier, u8::from(interface.has_carrier()));
    let queue_discipline = if interface.is_loopback() {
        LoopbackQueueDiscipline
    } else {
        DefaultQueueDiscipline
    };
    encoder.append_attribute(LinkAttributeQueueDiscipline, queue_discipline);
    encoder.append_attribute(LinkAttributeAddress, &interface.hardware_address);
    let broadcast = if interface.has_broadcast() {
        BroadcastHardwareAddress
    } else {
        NoHardwareAddress
    };
    encoder.append_attribute(LinkAttributeBroadcast, &broadcast);
    encoder.finish_message(start);
}

/// RTM_NEWADDR or RTM_DELADDR for the interface's IPv4 address.
pub fn encode_address<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    addressing: MessageAddressing,
    interface: &RouteInterface,
) {
    let start = encoder.begin_message(
        addressing.message_type,
        addressing.flags,
        addressing.sequence,
        addressing.port,
    );
    let address_flags = if interface.dynamic {
        0
    } else {
        PermanentAddressFlag
    };
    let scope = if interface.is_loopback() {
        RouteScope::Host
    } else {
        RouteScope::Universe
    };
    let information = WireRecordBuilder::<AddressInformationBytes>::new()
        .u8(Ipv4Family)
        .u8(interface.netmask.prefix_length())
        .u8(address_flags)
        .u8(scope as u8)
        .u32(interface.index)
        .build();
    encoder.append(&information);
    let address = interface.address.octets();
    encoder.append_attribute(AddressAttributeAddress, &address);
    encoder.append_attribute(AddressAttributeLocal, &address);
    encoder.append_attribute(AddressAttributeLabel, interface.name_attribute());
    if interface.has_broadcast() {
        let broadcast = interface.address.broadcast(interface.netmask);
        encoder.append_attribute(AddressAttributeBroadcast, &broadcast.octets());
    }
    encoder.append_attribute_u32(AddressAttributeFlags, u32::from(address_flags));
    let cache_information = WireRecordBuilder::<CacheInformationBytes>::new()
        .u32(ForeverLifetime) // preferred
        .u32(ForeverLifetime) // valid
        .u32(0) // created
        .u32(0) // updated
        .build();
    encoder.append_attribute(AddressAttributeCacheInformation, &cache_information);
    encoder.finish_message(start);
}

/// The interface's IPv4 routes, as RTM_NEWROUTE or RTM_DELROUTE: from the main table the
/// default route (when there is a gateway) and the connected subnet, except on loopback; from
/// the local table the subnet (loopback only, when narrower than a host) and the host route.
/// An interface without an address has none.
pub fn encode_routes<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    addressing: MessageAddressing,
    interface: &RouteInterface,
    tables: RouteTables,
) {
    if interface.address.is_unspecified() {
        return;
    }
    let prefix_length = interface.netmask.prefix_length();
    let subnet = interface.address.network(interface.netmask);
    if tables.main && !interface.is_loopback() {
        if !interface.gateway.is_unspecified() {
            let protocol = if interface.dynamic {
                RouteProtocol::Dhcp
            } else {
                RouteProtocol::Static
            };
            let default_route = RouteEntry {
                destination: Ipv4Address::Unspecified,
                prefix_length: 0,
                gateway: interface.gateway,
                table: RouteTable::Main,
                kind: RouteKind::Unicast,
                scope: RouteScope::Universe,
                protocol,
            };
            encode_route(encoder, addressing, interface, default_route);
        }
        if prefix_length != 0 {
            let connected = RouteEntry {
                destination: subnet,
                prefix_length,
                gateway: Ipv4Address::Unspecified,
                table: RouteTable::Main,
                kind: RouteKind::Unicast,
                scope: RouteScope::Link,
                protocol: RouteProtocol::Kernel,
            };
            encode_route(encoder, addressing, interface, connected);
        }
    }
    if tables.local {
        let local = |destination, prefix_length| RouteEntry {
            destination,
            prefix_length,
            gateway: Ipv4Address::Unspecified,
            table: RouteTable::Local,
            kind: RouteKind::Local,
            scope: RouteScope::Host,
            protocol: RouteProtocol::Kernel,
        };
        if interface.is_loopback() && prefix_length < HostPrefixLength {
            encode_route(encoder, addressing, interface, local(subnet, prefix_length));
        }
        encode_route(
            encoder,
            addressing,
            interface,
            local(interface.address, HostPrefixLength),
        );
    }
}

/// One route message: rtmsg, then table, destination (unless default), gateway (if any),
/// preferred source and output interface.
fn encode_route<Sink: ReplySink>(
    encoder: &mut MessageEncoder<Sink>,
    addressing: MessageAddressing,
    interface: &RouteInterface,
    route: RouteEntry,
) {
    /// rtm_src_len and rtm_tos: no source routing, no type of service.
    const NoSourcePrefix: u8 = 0;
    const NoTypeOfService: u8 = 0;
    /// rtm_flags.
    const NoRouteFlags: u32 = 0;
    let start = encoder.begin_message(
        addressing.message_type,
        addressing.flags,
        addressing.sequence,
        addressing.port,
    );
    let information = WireRecordBuilder::<RouteInformationBytes>::new()
        .u8(Ipv4Family)
        .u8(route.prefix_length)
        .u8(NoSourcePrefix)
        .u8(NoTypeOfService)
        .u8(route.table as u8)
        .u8(route.protocol as u8)
        .u8(route.scope as u8)
        .u8(route.kind as u8)
        .u32(NoRouteFlags)
        .build();
    encoder.append(&information);
    encoder.append_attribute_u32(RouteAttributeTable, u32::from(route.table as u8));
    if route.prefix_length != 0 {
        encoder.append_attribute(RouteAttributeDestination, &route.destination.octets());
    }
    if !route.gateway.is_unspecified() {
        encoder.append_attribute(RouteAttributeGateway, &route.gateway.octets());
    }
    encoder.append_attribute(RouteAttributePreferredSource, &interface.address.octets());
    encoder.append_attribute_u32(RouteAttributeOutputInterface, interface.index);
    encoder.finish_message(start);
}

#[cfg(test)]
mod tests {
    use super::super::NetlinkMessageEncoder::ReplyFraming;
    use super::super::NetlinkMessageEncoder::test_support::RecordingSink;
    use super::super::NetlinkMessageHeader::{MessageHeader, MessageHeaderBytes};
    use super::super::NetlinkRouteInterface::{
        BroadcastInterfaceFlag, InterfaceNameBytes, LoopbackHardwareType, LowerUpInterfaceFlag,
    };
    use super::*;
    use alloc::vec::Vec;

    const Addressing: MessageAddressing = MessageAddressing {
        message_type: 24,
        flags: 2,
        sequence: 3,
        port: 4,
    };

    fn named(text: &[u8]) -> [u8; InterfaceNameBytes] {
        let mut name = [0; InterfaceNameBytes];
        name[..text.len()].copy_from_slice(text);
        name
    }

    fn ethernet() -> RouteInterface {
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
        }
    }

    fn loopback() -> RouteInterface {
        RouteInterface {
            index: 1,
            flags: 0x49,
            mtu: 65536,
            address: Ipv4Address::from_network_order_word(0x0100_007f),
            netmask: Ipv4Address::from_network_order_word(0xff),
            gateway: Ipv4Address::Unspecified,
            hardware_type: LoopbackHardwareType,
            hardware_address: [0; 6],
            name: named(b"lo"),
            operational_state: 0,
            dynamic: false,
        }
    }

    fn encode(run: impl FnOnce(&mut MessageEncoder<RecordingSink>)) -> Vec<u8> {
        let mut encoder =
            MessageEncoder::new(ReplyFraming::empty(), 4096, 0, RecordingSink::default());
        run(&mut encoder);
        assert!(!encoder.has_failed());
        encoder.into_sink().bytes
    }

    /// Splits a byte run into (header, body) messages.
    fn messages(bytes: &[u8]) -> Vec<(MessageHeader, Vec<u8>)> {
        let mut found = Vec::new();
        let mut at = 0;
        while at < bytes.len() {
            let header = MessageHeader::read(&bytes[at..]).unwrap_or_default();
            let end = at + header.length as usize;
            found.push((header, bytes[at + MessageHeaderBytes..end].to_vec()));
            at = end;
        }
        found
    }

    /// The (type, payload) attributes after `skip` bytes of fixed header.
    fn attributes(body: &[u8], skip: usize) -> Vec<(u16, Vec<u8>)> {
        let mut found = Vec::new();
        let mut at = skip;
        while at + 4 <= body.len() {
            let length = u16::from_ne_bytes([body[at], body[at + 1]]) as usize;
            let kind = u16::from_ne_bytes([body[at + 2], body[at + 3]]);
            found.push((kind, body[at + 4..at + length].to_vec()));
            at += (length + 3) & !3;
        }
        found
    }

    #[test]
    fn link_message_carries_every_attribute_in_order() {
        let bytes = encode(|encoder| encode_link(encoder, Addressing, &ethernet(), 0x41));
        let found = messages(&bytes);
        assert_eq!(found.len(), 1);
        let (header, body) = &found[0];
        assert_eq!(header.message_type, 24);
        assert_eq!(header.length as usize, bytes.len());
        assert_eq!(body[0..2], [0, 0]);
        assert_eq!(body[2..4], 1u16.to_ne_bytes());
        assert_eq!(body[4..8], 2u32.to_ne_bytes());
        assert_eq!(body[8..12], 0x10003u32.to_ne_bytes());
        assert_eq!(body[12..16], 0x41u32.to_ne_bytes());
        let kinds: Vec<u16> = attributes(body, 16).iter().map(|(kind, _)| *kind).collect();
        assert_eq!(kinds, [3, 13, 16, 17, 4, 27, 30, 31, 32, 33, 6, 1, 2]);
        let values = attributes(body, 16);
        assert_eq!(values[0].1, b"eth0\0");
        assert_eq!(values[9].1, [1]);
        assert_eq!(values[10].1, b"pfifo_fast\0");
        assert_eq!(values[12].1, [0xff; 6]);
    }

    #[test]
    fn loopback_link_has_no_queue_discipline_or_broadcast() {
        let interface = RouteInterface {
            flags: 0x49 & !BroadcastInterfaceFlag & !LowerUpInterfaceFlag,
            ..loopback()
        };
        let bytes = encode(|encoder| encode_link(encoder, Addressing, &interface, 0));
        let values = attributes(&messages(&bytes)[0].1, 16);
        assert_eq!(values[9].1, [0]);
        assert_eq!(values[10].1, b"noqueue\0");
        assert_eq!(values[12].1, [0; 6]);
    }

    #[test]
    fn address_message_marks_static_addresses_permanent() {
        let bytes = encode(|encoder| encode_address(encoder, Addressing, &loopback()));
        let (_, body) = &messages(&bytes)[0];
        assert_eq!(
            body[0..4],
            [Ipv4Family, 8, PermanentAddressFlag, RouteScope::Host as u8]
        );
        let values = attributes(body, 8);
        let kinds: Vec<u16> = values.iter().map(|(kind, _)| *kind).collect();
        // No broadcast flag on lo: no IFA_BROADCAST.
        assert_eq!(kinds, [1, 2, 3, 8, 6]);
        assert_eq!(values[0].1, 0x0100_007fu32.to_ne_bytes());
        assert_eq!(values[3].1, 0x80u32.to_ne_bytes());
        assert_eq!(values[4].1[0..8], [0xff; 8]);
        assert_eq!(values[4].1[8..16], [0; 8]);
    }

    #[test]
    fn dynamic_address_with_broadcast_reports_it() {
        let bytes = encode(|encoder| encode_address(encoder, Addressing, &ethernet()));
        let (_, body) = &messages(&bytes)[0];
        assert_eq!(body[0..4], [Ipv4Family, 24, 0, RouteScope::Universe as u8]);
        let values = attributes(body, 8);
        let kinds: Vec<u16> = values.iter().map(|(kind, _)| *kind).collect();
        assert_eq!(kinds, [1, 2, 3, 4, 8, 6]);
        assert_eq!(values[3].1, 0xff02_000au32.to_ne_bytes());
    }

    fn route_summaries(bytes: &[u8]) -> Vec<(u8, u8, u8, u8, u8, Vec<u16>)> {
        messages(bytes)
            .iter()
            .map(|(_, body)| {
                let kinds = attributes(body, 12).iter().map(|(kind, _)| *kind).collect();
                (body[1], body[4], body[5], body[6], body[7], kinds)
            })
            .collect()
    }

    #[test]
    fn ethernet_routes_cover_both_tables() {
        let all = RouteTables {
            main: true,
            local: true,
        };
        let bytes = encode(|encoder| encode_routes(encoder, Addressing, &ethernet(), all));
        assert_eq!(
            route_summaries(&bytes),
            [
                (0, 254, 16, 0, 1, alloc::vec![15, 5, 7, 4]),
                (24, 254, 2, 253, 1, alloc::vec![15, 1, 7, 4]),
                (32, 255, 2, 254, 2, alloc::vec![15, 1, 7, 4]),
            ]
        );
    }

    #[test]
    fn static_gateway_and_loopback_routes() {
        let static_ethernet = RouteInterface {
            dynamic: false,
            ..ethernet()
        };
        let main = RouteTables {
            main: true,
            local: false,
        };
        let bytes = encode(|encoder| encode_routes(encoder, Addressing, &static_ethernet, main));
        assert_eq!(route_summaries(&bytes)[0].2, RouteProtocol::Static as u8);
        let local = RouteTables {
            main: true,
            local: true,
        };
        let bytes = encode(|encoder| encode_routes(encoder, Addressing, &loopback(), local));
        // Loopback skips the main table and adds its subnet to the local one.
        assert_eq!(
            route_summaries(&bytes),
            [
                (8, 255, 2, 254, 2, alloc::vec![15, 1, 7, 4]),
                (32, 255, 2, 254, 2, alloc::vec![15, 1, 7, 4]),
            ]
        );
    }

    #[test]
    fn no_address_means_no_routes() {
        let interface = RouteInterface {
            address: Ipv4Address::Unspecified,
            ..ethernet()
        };
        let all = RouteTables {
            main: true,
            local: true,
        };
        assert!(encode(|encoder| encode_routes(encoder, Addressing, &interface, all)).is_empty());
    }
}
