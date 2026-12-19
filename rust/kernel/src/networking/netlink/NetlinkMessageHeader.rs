//! The netlink message header (Linux `nlmsghdr`) and the NETLINK_ROUTE message types and flags
//! Brook uses. Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use super::NetlinkWireFields::{WireRecordBuilder, u16_at, u32_at};

/// Bytes of a message header; every message starts with one.
pub(crate) const MessageHeaderBytes: usize = 16;

// RTM_* message types (linux/rtnetlink.h).
pub(crate) const RouteNewLink: u16 = 16;
pub(crate) const RouteGetLink: u16 = 18;
pub(crate) const RouteNewAddress: u16 = 20;
pub(crate) const RouteGetAddress: u16 = 22;
pub(crate) const RouteNewRoute: u16 = 24;
pub(crate) const RouteGetRoute: u16 = 26;
/// NLMSG_ERROR: an acknowledgement (code 0) or an error reply.
pub(crate) const ErrorMessageType: u16 = 2;
/// NLMSG_DONE: ends a multi-part dump.
pub(crate) const DoneMessageType: u16 = 3;

// NLM_F_* header flags (linux/netlink.h).
/// NLM_F_REQUEST: set on every request from userspace.
pub(crate) const RequestFlag: u16 = 0x1;
/// NLM_F_MULTI: the message is part of a multi-part reply.
pub(crate) const MultipartFlag: u16 = 0x2;
/// NLM_F_ACK: the sender wants an acknowledgement.
pub(crate) const AcknowledgeFlag: u16 = 0x4;
/// NLM_F_DUMP: NLM_F_ROOT | NLM_F_MATCH, both bits required.
pub(crate) const DumpFlags: u16 = 0x300;
/// NLM_F_CAPPED on an error reply: it carries the request's header only, not its payload.
pub(crate) const CappedErrorFlag: u16 = 0x100;
/// NLM_F_EXCL | NLM_F_CREATE: the new-object flags `ip address add` sends.
pub(crate) const NewObjectFlags: u16 = 0x600;

// Field offsets inside the header.
const LengthOffset: usize = 0;
const TypeOffset: usize = 4;
const FlagsOffset: usize = 6;
const SequenceOffset: usize = 8;
const PortOffset: usize = 12;

/// One `nlmsghdr`: the length covers the header and everything after it.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MessageHeader {
    pub length: u32,
    pub message_type: u16,
    pub flags: u16,
    pub sequence: u32,
    pub port: u32,
}

impl MessageHeader {
    /// The header as it is sent: native endian, no padding.
    pub fn to_bytes(&self) -> [u8; MessageHeaderBytes] {
        WireRecordBuilder::new()
            .u32(self.length)
            .u16(self.message_type)
            .u16(self.flags)
            .u32(self.sequence)
            .u32(self.port)
            .build()
    }

    /// The header at the start of `bytes`, or None when they are shorter than one.
    pub fn read(bytes: &[u8]) -> Option<Self> {
        Some(Self {
            length: u32_at(bytes, LengthOffset)?,
            message_type: u16_at(bytes, TypeOffset)?,
            flags: u16_at(bytes, FlagsOffset)?,
            sequence: u32_at(bytes, SequenceOffset)?,
            port: u32_at(bytes, PortOffset)?,
        })
    }

    /// A dump request sets both NLM_F_ROOT and NLM_F_MATCH.
    pub fn is_dump(&self) -> bool {
        self.flags & DumpFlags == DumpFlags
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const Sample: MessageHeader = MessageHeader {
        length: 0x0102_0304,
        message_type: RouteGetLink,
        flags: 0x0301,
        sequence: 77,
        port: 0xdead_beef,
    };

    #[test]
    fn to_bytes_matches_the_linux_layout() {
        let bytes = Sample.to_bytes();
        assert_eq!(bytes[0..4], 0x0102_0304u32.to_ne_bytes());
        assert_eq!(bytes[4..6], RouteGetLink.to_ne_bytes());
        assert_eq!(bytes[6..8], 0x0301u16.to_ne_bytes());
        assert_eq!(bytes[8..12], 77u32.to_ne_bytes());
        assert_eq!(bytes[12..16], 0xdead_beefu32.to_ne_bytes());
    }

    #[test]
    fn read_inverts_to_bytes_and_refuses_short_input() {
        let bytes = Sample.to_bytes();
        assert_eq!(MessageHeader::read(&bytes), Some(Sample));
        assert_eq!(MessageHeader::read(&bytes[..15]), None);
        let mut longer = [0u8; 20];
        longer[..16].copy_from_slice(&bytes);
        assert_eq!(MessageHeader::read(&longer), Some(Sample));
    }

    #[test]
    fn is_dump_needs_both_bits() {
        let with = |flags| MessageHeader { flags, ..Sample };
        assert!(with(0x301).is_dump());
        assert!(with(0x300).is_dump());
        assert!(!with(0x101).is_dump());
        assert!(!with(0x201).is_dump());
    }
}
