//! The only NETLINK_ROUTE changes Brook accepts: the two requests a sandbox (Chromium's, or
//! `unshare -n`) sends to bring up `lo` in a fresh network namespace. Brook creates every
//! private namespace with `lo` up and 127.0.0.1/8 already on it, so these requests are checked
//! to be exactly that setup and acknowledged; any other change is refused.
//! Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use super::NetlinkMessageHeader::{
    AcknowledgeFlag, MessageHeader, NewObjectFlags, RequestFlag, RouteNewLink,
};
use super::NetlinkRouteMessages::{Ipv4Family, RouteScope};
use super::NetlinkRouteRequest::RouteRequestError;
use super::NetlinkWireFields::{u8_at, u32_at};

/// The namespace-local loopback interface's index.
const LoopbackIndex: u32 = 1;
/// IFF_UP, the one flag the link request may set and change.
const InterfaceUpFlag: u32 = 0x1;

/// RTM_NEWLINK for `lo`: NLM_F_REQUEST | NLM_F_ACK and an `ifinfomsg` with family, padding and
/// type all zero, index 1, IFF_UP set and changed.
const LinkUpRequestFlags: u16 = RequestFlag | AcknowledgeFlag;
const LinkUpPayloadBytes: usize = 16;
const LinkHeaderWordOffset: usize = 0;
const LinkIndexOffset: usize = 4;
const LinkFlagsOffset: usize = 8;
const LinkChangeOffset: usize = 12;

/// RTM_NEWADDR for 127.0.0.1/8 on `lo`: an `ifaddrmsg` (family, prefix, flags, scope, index),
/// then IFA_ADDRESS and IFA_LOCAL, each 127.0.0.1, in either order.
const AddressSetupFlags: u16 = RequestFlag | AcknowledgeFlag | NewObjectFlags;
const AddressSetupPayloadBytes: usize = 24;
const LoopbackPrefixLength: u8 = 8;
/// IFA_F_PERMANENT.
const PermanentAddressFlag: u8 = 0x80;
const AddressFamilyOffset: usize = 0;
const AddressPrefixOffset: usize = 1;
const AddressFlagsOffset: usize = 2;
const AddressScopeOffset: usize = 3;
const AddressIndexOffset: usize = 4;
const AddressInformationBytes: usize = 8;
/// Each address attribute: a 4-byte rtattr header and the four address bytes.
const AttributeHeaderBytes: usize = 4;
const AddressAttributeBytes: usize = 8;
const AddressAttributeType: u8 = 1;
const LocalAttributeType: u8 = 2;
const LoopbackAddress: [u8; 4] = [127, 0, 0, 1];

/// Checks an RTM_NEWLINK or RTM_NEWADDR against the loopback setup. `permitted` is whether the
/// sender may configure its namespace (CAP_NET_ADMIN over a private one).
pub fn check_loopback_setup(
    header: &MessageHeader,
    payload: &[u8],
    permitted: bool,
) -> Result<(), RouteRequestError> {
    if !permitted {
        return Err(RouteRequestError::UnsupportedRequest);
    }
    let accepted = if header.message_type == RouteNewLink {
        is_link_up_request(header, payload)
    } else {
        is_loopback_address_request(header, payload)
    };
    if accepted {
        Ok(())
    } else {
        Err(RouteRequestError::InvalidRequest)
    }
}

fn is_link_up_request(header: &MessageHeader, payload: &[u8]) -> bool {
    header.flags == LinkUpRequestFlags
        && payload.len() == LinkUpPayloadBytes
        && u32_at(payload, LinkHeaderWordOffset) == Some(0)
        && u32_at(payload, LinkIndexOffset) == Some(LoopbackIndex)
        && u32_at(payload, LinkFlagsOffset) == Some(InterfaceUpFlag)
        && u32_at(payload, LinkChangeOffset) == Some(InterfaceUpFlag)
}

fn is_loopback_address_request(header: &MessageHeader, payload: &[u8]) -> bool {
    let information_matches = header.flags & !AddressSetupFlags == 0
        && header.flags & AcknowledgeFlag != 0
        && payload.len() == AddressSetupPayloadBytes
        && u8_at(payload, AddressFamilyOffset) == Some(Ipv4Family)
        && u8_at(payload, AddressPrefixOffset) == Some(LoopbackPrefixLength)
        && u8_at(payload, AddressFlagsOffset) == Some(PermanentAddressFlag)
        && u8_at(payload, AddressScopeOffset) == Some(RouteScope::Host as u8)
        && u32_at(payload, AddressIndexOffset) == Some(LoopbackIndex);
    if !information_matches {
        return false;
    }
    let attributes = payload.get(AddressInformationBytes..).unwrap_or_default();
    let mut seen = AttributesSeen::default();
    attributes
        .chunks(AddressAttributeBytes)
        .all(|attribute| seen.accept(attribute))
}

/// Which of IFA_ADDRESS and IFA_LOCAL a request has carried so far; each may appear once.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct AttributesSeen {
    address: bool,
    local: bool,
}

impl AttributesSeen {
    /// Whether `attribute` is an 8-byte IFA_ADDRESS or IFA_LOCAL of 127.0.0.1 not seen before.
    fn accept(&mut self, attribute: &[u8]) -> bool {
        /// The rtattr header's bytes: rta_len low and high, then rta_type low and high. The C++
        /// checked each byte, so a length or type above 255 is refused here too.
        const LengthLowOffset: usize = 0;
        const LengthHighOffset: usize = 1;
        const TypeLowOffset: usize = 2;
        const TypeHighOffset: usize = 3;
        const AttributeLengthLow: u8 = AddressAttributeBytes as u8;
        let header = [
            u8_at(attribute, LengthLowOffset),
            u8_at(attribute, LengthHighOffset),
            u8_at(attribute, TypeLowOffset),
            u8_at(attribute, TypeHighOffset),
        ];
        let [Some(length_low), Some(0), Some(attribute_type), Some(0)] = header else {
            return false;
        };
        if length_low != AttributeLengthLow {
            return false;
        }
        let already = match attribute_type {
            AddressAttributeType => &mut self.address,
            LocalAttributeType => &mut self.local,
            _ => return false,
        };
        if *already
            || attribute.get(AttributeHeaderBytes..AddressAttributeBytes)
                != Some(&LoopbackAddress[..])
        {
            return false;
        }
        *already = true;
        true
    }
}

#[cfg(test)]
mod tests {
    use super::super::NetlinkMessageHeader::RouteNewAddress;
    use super::*;
    use alloc::vec::Vec;

    fn header(message_type: u16, flags: u16) -> MessageHeader {
        MessageHeader {
            length: 0,
            message_type,
            flags,
            sequence: 0,
            port: 0,
        }
    }

    fn link_up() -> Vec<u8> {
        [0u32, 1, 1, 1]
            .iter()
            .flat_map(|word| word.to_ne_bytes())
            .collect()
    }

    fn address_setup() -> Vec<u8> {
        let mut payload = alloc::vec![2, 8, 128, 254];
        payload.extend_from_slice(&1u32.to_ne_bytes());
        payload.extend_from_slice(&[8, 0, 1, 0, 127, 0, 0, 1, 8, 0, 2, 0, 127, 0, 0, 1]);
        payload
    }

    #[test]
    fn nothing_is_accepted_without_permission() {
        assert_eq!(
            check_loopback_setup(&header(RouteNewLink, 5), &link_up(), false),
            Err(RouteRequestError::UnsupportedRequest)
        );
    }

    #[test]
    fn the_link_up_request_is_accepted_exactly() {
        let link = header(RouteNewLink, 5);
        assert_eq!(check_loopback_setup(&link, &link_up(), true), Ok(()));
        // Without the acknowledge flag, and with flags the address request may carry but this may not.
        for flags in [0x1, 0x205, 0x405, 0x605] {
            assert_eq!(
                check_loopback_setup(&header(RouteNewLink, flags), &link_up(), true),
                Err(RouteRequestError::InvalidRequest),
                "{flags:#x}"
            );
        }
        assert_eq!(
            check_loopback_setup(&link, &link_up()[..15], true),
            Err(RouteRequestError::InvalidRequest)
        );
        for byte in 0..16 {
            let mut changed = link_up();
            changed[byte] ^= 0x10;
            assert_eq!(
                check_loopback_setup(&link, &changed, true),
                Err(RouteRequestError::InvalidRequest),
                "byte {byte}"
            );
        }
    }

    #[test]
    fn the_address_request_is_accepted_in_either_attribute_order() {
        for flags in [0x5, 0x605, 0x405, 0x205] {
            assert_eq!(
                check_loopback_setup(&header(RouteNewAddress, flags), &address_setup(), true),
                Ok(())
            );
        }
        let mut swapped = address_setup();
        swapped[10] = 2;
        swapped[18] = 1;
        assert_eq!(
            check_loopback_setup(&header(RouteNewAddress, 5), &swapped, true),
            Ok(())
        );
    }

    #[test]
    fn the_address_request_refuses_every_other_shape() {
        let address = header(RouteNewAddress, 5);
        for flags in [0x1, 0x105, 0x805] {
            assert_eq!(
                check_loopback_setup(&header(RouteNewAddress, flags), &address_setup(), true),
                Err(RouteRequestError::InvalidRequest),
                "flags {flags:#x}"
            );
        }
        assert_eq!(
            check_loopback_setup(&address, &address_setup()[..23], true),
            Err(RouteRequestError::InvalidRequest)
        );
        for byte in 0..24 {
            let mut changed = address_setup();
            changed[byte] ^= 0x40;
            assert_eq!(
                check_loopback_setup(&address, &changed, true),
                Err(RouteRequestError::InvalidRequest),
                "byte {byte}"
            );
        }
        let mut repeated = address_setup();
        repeated[18] = 1;
        assert_eq!(
            check_loopback_setup(&address, &repeated, true),
            Err(RouteRequestError::InvalidRequest)
        );
    }

    #[test]
    fn attributes_seen_accepts_each_kind_once() {
        let mut seen = AttributesSeen::default();
        assert!(seen.accept(&[8, 0, 1, 0, 127, 0, 0, 1]));
        assert!(!seen.accept(&[8, 0, 1, 0, 127, 0, 0, 1]));
        assert!(seen.accept(&[8, 0, 2, 0, 127, 0, 0, 1]));
        assert!(!AttributesSeen::default().accept(&[8, 0, 3, 0, 127, 0, 0, 1]));
        assert!(!AttributesSeen::default().accept(&[8, 0, 1]));
        assert!(!AttributesSeen::default().accept(&[9, 0, 1, 0, 127, 0, 0, 1]));
    }
}
