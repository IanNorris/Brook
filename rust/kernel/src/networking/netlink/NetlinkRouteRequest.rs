//! Reading NETLINK_ROUTE requests from userspace: framing one message, classifying a query, and
//! finding the interface a link query selects. The bytes come straight from a process
//! (Chromium's AddressTrackerLinux, glibc, iproute2), so every read is bounds checked and a
//! malformed request is refused, never trusted. Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use super::NetlinkMessageEncoder::align_netlink;
use super::NetlinkMessageHeader::{
    MessageHeader, MessageHeaderBytes, RequestFlag, RouteGetAddress, RouteGetLink, RouteGetRoute,
};
use super::NetlinkRouteInterface::InterfaceNameBytes;
use super::NetlinkRouteMessages::{Ipv4Family, LinkAttributeInterfaceName};
use super::NetlinkWireFields::{i32_at, little_endian_u16_at};

/// AF_UNSPEC, AF_INET6 and AF_PACKET: the other families a dump may ask for.
pub(crate) const UnspecifiedFamily: u8 = 0;
pub(crate) const Ipv6Family: u8 = 10;
pub(crate) const PacketFamily: u8 = 17;

/// Bytes of `ifinfomsg`, the fixed part of a link request, and where its ifi_index sits.
const LinkInformationBytes: usize = 16;
const LinkIndexOffset: usize = 4;
/// Bytes of an attribute header (length, then type).
const AttributeHeaderBytes: usize = 4;
/// The type bits of `rta_type`; the top two are NLA_F_NESTED and NLA_F_NET_BYTEORDER.
const AttributeTypeMask: u16 = 0x3fff;

/// Why a request got an error reply, as the negative Linux errno the reply carries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RouteRequestError {
    /// EINVAL: malformed, or a setup Brook does not allow.
    InvalidRequest,
    /// ENODEV: the selected interface does not exist.
    NoDevice,
    /// EOPNOTSUPP: a request Brook does not answer.
    UnsupportedRequest,
    /// EAFNOSUPPORT: a dump for an unknown address family.
    UnsupportedFamily,
}

// Linux errno values (asm-generic/errno-base.h, errno.h).
const InvalidArgumentErrno: i32 = 22; // EINVAL
const NoSuchDeviceErrno: i32 = 19; // ENODEV
const OperationNotSupportedErrno: i32 = 95; // EOPNOTSUPP
const AddressFamilyNotSupportedErrno: i32 = 97; // EAFNOSUPPORT

impl RouteRequestError {
    /// The negative errno an NLMSG_ERROR reply carries.
    pub fn error_number(self) -> i32 {
        let errno = match self {
            Self::InvalidRequest => InvalidArgumentErrno,
            Self::NoDevice => NoSuchDeviceErrno,
            Self::UnsupportedRequest => OperationNotSupportedErrno,
            Self::UnsupportedFamily => AddressFamilyNotSupportedErrno,
        };
        -errno
    }
}

/// One framed request: its header and the payload its length covers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RouteRequest<'input> {
    pub header: MessageHeader,
    pub payload: &'input [u8],
}

impl RouteRequest<'_> {
    /// The first payload byte is the family in every RTM_GET* request; none means unspecified.
    pub fn family(&self) -> u8 {
        self.payload.first().copied().unwrap_or(UnspecifiedFamily)
    }

    /// Bytes from this message to the next one, alignment included.
    pub fn aligned_length(&self) -> u64 {
        align_netlink(self.header.length)
    }
}

/// The message at the start of `input`, or None when it is not a request: shorter than a
/// header, a length outside `[header, input]`, or no NLM_F_REQUEST.
pub fn read_request(input: &[u8]) -> Option<RouteRequest<'_>> {
    let header = MessageHeader::read(input)?;
    let length = usize::try_from(header.length).ok()?;
    if length < MessageHeaderBytes || length > input.len() || header.flags & RequestFlag == 0 {
        return None;
    }
    let payload = input.get(MessageHeaderBytes..length)?;
    Some(RouteRequest { header, payload })
}

/// Whether Brook answers a query: an RTM_GET* for links, addresses or routes with a payload;
/// only links can be fetched singly, and a dump of addresses or routes must name a family Brook
/// knows. Checked in this order, as the C++ did.
pub fn query_status(request: &RouteRequest<'_>) -> Result<(), RouteRequestError> {
    let message_type = request.header.message_type;
    if ![RouteGetLink, RouteGetAddress, RouteGetRoute].contains(&message_type) {
        return Err(RouteRequestError::UnsupportedRequest);
    }
    if request.payload.is_empty() {
        return Err(RouteRequestError::InvalidRequest);
    }
    if !request.header.is_dump() && message_type != RouteGetLink {
        return Err(RouteRequestError::UnsupportedRequest);
    }
    let known_family =
        [UnspecifiedFamily, Ipv4Family, Ipv6Family, PacketFamily].contains(&request.family());
    if message_type != RouteGetLink && !known_family {
        return Err(RouteRequestError::UnsupportedFamily);
    }
    Ok(())
}

/// How a single link query names its interface: iproute2 uses ifi_index, or IFLA_IFNAME when
/// the index is 0.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct LinkSelector<'input> {
    pub index: i32,
    /// The last IFLA_IFNAME attribute's payload, when there is one (it may be empty).
    pub name: Option<&'input [u8]>,
}

impl LinkSelector<'_> {
    pub fn selects_by_index(&self) -> bool {
        self.index > 0
    }
}

/// The selector in a link request's payload. A payload shorter than `ifinfomsg` selects
/// nothing; the attribute walk stops at the first attribute whose length is impossible.
pub fn read_link_selector(payload: &[u8]) -> LinkSelector<'_> {
    if payload.len() < LinkInformationBytes {
        return LinkSelector::default();
    }
    let mut selector = LinkSelector {
        index: i32_at(payload, LinkIndexOffset).unwrap_or(0),
        name: None,
    };
    let mut at = LinkInformationBytes;
    while let Some(attribute) = payload.get(at..) {
        let (Some(length), Some(attribute_type)) = (
            little_endian_u16_at(attribute, 0),
            little_endian_u16_at(attribute, 2),
        ) else {
            break;
        };
        let length = usize::from(length);
        if length < AttributeHeaderBytes || length > attribute.len() {
            break;
        }
        if attribute_type & AttributeTypeMask == LinkAttributeInterfaceName {
            selector.name = attribute.get(AttributeHeaderBytes..length);
        }
        // length fits in u16, so neither the alignment nor the sum can wrap.
        at = at.saturating_add(align_netlink(length as u32) as usize);
    }
    selector
}

/// Whether a requested name equals an interface's: they match up to the requested name's first
/// NUL (or its end), and the interface's name ends there. Names of 16 or more bytes never match.
pub fn same_name(requested: &[u8], name: &[u8; InterfaceNameBytes]) -> bool {
    let compared = requested
        .iter()
        .take(InterfaceNameBytes)
        .take_while(|&&byte| byte != 0);
    let mut matched = 0;
    for (&wanted, &have) in compared.zip(name.iter()) {
        if wanted != have {
            return false;
        }
        matched += 1;
    }
    matched < InterfaceNameBytes && name.get(matched) == Some(&0)
}

#[cfg(test)]
mod tests {
    use super::super::NetlinkMessageHeader::{RouteNewLink, RouteNewRoute};
    use super::*;
    use alloc::vec::Vec;

    fn message(message_type: u16, flags: u16, payload: &[u8]) -> Vec<u8> {
        let header = MessageHeader {
            length: (MessageHeaderBytes + payload.len()) as u32,
            message_type,
            flags,
            sequence: 5,
            port: 777,
        };
        let mut bytes = header.to_bytes().to_vec();
        bytes.extend_from_slice(payload);
        bytes
    }

    fn request(bytes: &[u8]) -> RouteRequest<'_> {
        read_request(bytes).unwrap_or(RouteRequest {
            header: MessageHeader::default(),
            payload: &[],
        })
    }

    #[test]
    fn error_numbers_are_the_linux_values() {
        assert_eq!(RouteRequestError::InvalidRequest.error_number(), -22);
        assert_eq!(RouteRequestError::NoDevice.error_number(), -19);
        assert_eq!(RouteRequestError::UnsupportedRequest.error_number(), -95);
        assert_eq!(RouteRequestError::UnsupportedFamily.error_number(), -97);
    }

    #[test]
    fn read_request_frames_one_message() {
        let mut bytes = message(RouteGetLink, 1, &[2, 0, 0]);
        bytes.extend_from_slice(&[0xee; 5]);
        let framed = request(&bytes);
        assert_eq!(framed.header.length, 19);
        assert_eq!(framed.payload, [2, 0, 0]);
        assert_eq!(framed.family(), 2);
        assert_eq!(framed.aligned_length(), 20);
    }

    #[test]
    fn read_request_refuses_bad_framing() {
        let good = message(RouteGetLink, 1, &[2]);
        assert!(read_request(&good[..15]).is_none());
        assert!(read_request(&good[..16]).is_none());
        let unflagged = message(RouteGetLink, 0, &[2]);
        assert!(read_request(&unflagged).is_none());
        let mut short_length = good.clone();
        short_length[0..4].copy_from_slice(&15u32.to_ne_bytes());
        assert!(read_request(&short_length).is_none());
        let mut huge_length = good;
        huge_length[0..4].copy_from_slice(&u32::MAX.to_ne_bytes());
        assert!(read_request(&huge_length).is_none());
    }

    #[test]
    fn empty_payload_has_unspecified_family() {
        let bytes = message(RouteGetLink, 1, &[]);
        assert_eq!(request(&bytes).family(), UnspecifiedFamily);
    }

    #[test]
    fn query_status_checks_in_the_cpp_order() {
        let status = |message_type, flags, payload: &[u8]| {
            let bytes = message(message_type, flags, payload);
            query_status(&request(&bytes))
        };
        assert_eq!(
            status(RouteNewLink, 0x301, &[2]),
            Err(RouteRequestError::UnsupportedRequest)
        );
        assert_eq!(
            status(RouteGetRoute, 0x301, &[]),
            Err(RouteRequestError::InvalidRequest)
        );
        assert_eq!(
            status(RouteGetRoute, 0x101, &[2]),
            Err(RouteRequestError::UnsupportedRequest)
        );
        assert_eq!(
            status(RouteGetAddress, 0x301, &[99]),
            Err(RouteRequestError::UnsupportedFamily)
        );
        assert_eq!(status(RouteGetLink, 0x1, &[99]), Ok(()));
        for family in [0, 2, 10, 17] {
            assert_eq!(status(RouteGetRoute, 0x301, &[family]), Ok(()));
        }
        assert_eq!(
            status(RouteNewRoute, 0x301, &[2]),
            Err(RouteRequestError::UnsupportedRequest)
        );
    }

    fn link_payload(index: i32, attributes: &[u8]) -> Vec<u8> {
        let mut payload = alloc::vec![0u8; 16];
        payload[4..8].copy_from_slice(&index.to_ne_bytes());
        payload.extend_from_slice(attributes);
        payload
    }

    /// The selector's index and name, owned, for a link payload with `attributes`.
    fn selected(index: i32, attributes: &[u8]) -> (i32, Option<Vec<u8>>) {
        let payload = link_payload(index, attributes);
        let selector = read_link_selector(&payload);
        (selector.index, selector.name.map(<[u8]>::to_vec))
    }

    #[test]
    fn link_selector_reads_index_and_last_name() {
        assert_eq!(read_link_selector(&[0; 15]), LinkSelector::default());
        let payload = link_payload(7, &[]);
        let by_index = read_link_selector(&payload);
        assert!(by_index.selects_by_index());
        assert_eq!(selected(7, &[]), (7, None));
        let named = [
            7, 0, 3, 0x80, b'l', b'o', 0, 0, 9, 0, 3, 0, b'e', b't', b'h', b'0', 0,
        ];
        let payload = link_payload(0, &named);
        assert!(!read_link_selector(&payload).selects_by_index());
        // The type's flag bits are masked off; the last name wins.
        assert_eq!(selected(0, &named), (0, Some(b"eth0\0".to_vec())));
        assert_eq!(selected(0, &[4, 0, 3, 0]), (0, Some(Vec::new())));
    }

    #[test]
    fn link_selector_stops_at_impossible_lengths() {
        let too_short = [3, 0, 3, 0, 7, 0, 3, 0, b'l', b'o', 0];
        assert_eq!(selected(0, &too_short).1, None);
        assert_eq!(selected(0, &[9, 0, 3, 0, b'l', b'o', 0, 0]).1, None);
        assert_eq!(selected(0, &[8, 0, 3]).1, None);
        // An unaligned final attribute is read, then the walk ends past the payload.
        assert_eq!(
            selected(0, &[7, 0, 3, 0, b'l', b'o', 0]).1,
            Some(b"lo\0".to_vec())
        );
        // A name attribute that claims more than the payload ends the walk; the name before it stays.
        let name_then_overrun = [7, 0, 3, 0, b'l', b'o', 0, 0, 9, 0, 3, 0, b'x', b'y', 0, 0];
        assert_eq!(selected(0, &name_then_overrun).1, Some(b"lo\0".to_vec()));
    }

    fn named(text: &[u8]) -> [u8; InterfaceNameBytes] {
        let mut name = [0; InterfaceNameBytes];
        name[..text.len()].copy_from_slice(text);
        name
    }

    #[test]
    fn same_name_matches_up_to_the_first_nul() {
        assert!(same_name(b"lo", &named(b"lo")));
        assert!(same_name(b"lo\0junk", &named(b"lo")));
        assert!(!same_name(b"l", &named(b"lo")));
        assert!(!same_name(b"lo0", &named(b"lo")));
        assert!(!same_name(b"eth0", &named(b"lo")));
        assert!(same_name(b"", &named(b"")));
        assert!(!same_name(b"", &named(b"lo")));
        assert!(same_name(b"long-interfacex", &named(b"long-interfacex")));
        // Sixteen bytes and no NUL never match, even an interface with the same 16 bytes.
        assert!(!same_name(b"0123456789abcdef", &named(b"0123456789abcdef")));
    }
}
