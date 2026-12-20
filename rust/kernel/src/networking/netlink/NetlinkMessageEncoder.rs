//! The netlink byte encoder: appends messages and their attributes to a reply of fixed capacity,
//! and frames the reply into datagrams. A reply that runs out of room, or of datagrams, is failed
//! for good: every later append is ignored, so a failed reply publishes nothing.
//!
//! The encoder writes through a [`ReplySink`], so the same code runs twice: once measuring (the
//! plan pass, which touches no output) and, only when that pass did not fail, once writing. The
//! output therefore stays untouched when a reply fails (docs/brook/unsafe-policy.md section 4:
//! out-buffers are written only on success). Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

use super::NetlinkMessageHeader::{
    CappedErrorFlag, DoneMessageType, ErrorMessageType, MessageHeader, MessageHeaderBytes,
    MultipartFlag,
};
use super::NetlinkWireFields::WireRecordBuilder;

/// Datagram size for multi-part dumps, matching Linux NLMSG_GOODSIZE on 4 KiB pages. glibc
/// getifaddrs and Chromium receive with 4096-byte buffers and treat MSG_TRUNC as failure, so no
/// datagram may exceed this. A caller's limit of 0 means this one.
pub const RouteDatagramLimit: u32 = 3776;
/// The most datagrams one reply is split into; one more fails the reply.
pub const RouteMaximumDatagrams: usize = 32;
/// Messages and attributes start on 4-byte boundaries (NLMSG_ALIGN, RTA_ALIGN).
pub(crate) const NetlinkAlignment: u32 = 4;
/// Bytes of an attribute header (`rtattr`: length, then type).
pub(crate) const AttributeHeaderBytes: u16 = 4;

/// An error reply: its header, the error code, then a copy of the request's header.
const ErrorMessageBytes: u32 = 2 * MessageHeaderBytes as u32 + size_of::<i32>() as u32;
/// Zero bytes the widest attribute padding takes from.
const PaddingZeros: [u8; NetlinkAlignment as usize - 1] = [0; NetlinkAlignment as usize - 1];

/// `size` rounded up to the netlink alignment. Wider than its input, so it cannot wrap.
pub fn align_netlink(size: u32) -> u64 {
    let mask = u64::from(NetlinkAlignment - 1);
    (u64::from(size) + mask) & !mask
}

/// How far a reply has got: the bytes used, whether it failed, and its datagram framing. All
/// zero is the empty reply. Every datagram holds whole messages: datagram `i` is
/// `[datagram_offset(i), datagram_offset(i + 1))` for `i < datagram_count()`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ReplyFraming {
    used: u32,
    failed: bool,
    /// Where the datagram still being filled starts.
    open_datagram_start: u32,
    completed_datagrams: usize,
    /// Starts of the completed datagrams, in order; entries from `completed_datagrams` on are 0.
    completed_starts: [u32; RouteMaximumDatagrams],
}

/// Why framing handed back by C++ was not one this encoder could have produced.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReplyFramingError {
    /// More bytes used than the reply holds.
    UsedPastCapacity,
    /// The open datagram starts after the end of the reply.
    OpenDatagramPastUsed,
    TooManyDatagrams,
    /// Completed datagram starts are not in order, or one is after the open datagram.
    StartsOutOfOrder,
}

impl Default for ReplyFraming {
    fn default() -> Self {
        Self::empty()
    }
}

impl ReplyFraming {
    pub const fn empty() -> Self {
        Self {
            used: 0,
            failed: false,
            open_datagram_start: 0,
            completed_datagrams: 0,
            completed_starts: [0; RouteMaximumDatagrams],
        }
    }

    /// Framing from an earlier call on the same reply, checked against the reply's `capacity`.
    /// Only the first `completed_datagrams` starts are kept.
    pub fn resume(
        used: u32,
        failed: bool,
        open_datagram_start: u32,
        completed_datagrams: u32,
        completed_starts: &[u32; RouteMaximumDatagrams],
        capacity: u32,
    ) -> Result<Self, ReplyFramingError> {
        if used > capacity {
            return Err(ReplyFramingError::UsedPastCapacity);
        }
        if open_datagram_start > used {
            return Err(ReplyFramingError::OpenDatagramPastUsed);
        }
        let completed = usize::try_from(completed_datagrams)
            .ok()
            .filter(|&count| count <= RouteMaximumDatagrams)
            .ok_or(ReplyFramingError::TooManyDatagrams)?;
        let mut kept = [0; RouteMaximumDatagrams];
        let mut previous = 0;
        for (target, &start) in kept.iter_mut().zip(completed_starts).take(completed) {
            if start < previous || start > open_datagram_start {
                return Err(ReplyFramingError::StartsOutOfOrder);
            }
            *target = start;
            previous = start;
        }
        Ok(Self {
            used,
            failed,
            open_datagram_start,
            completed_datagrams: completed,
            completed_starts: kept,
        })
    }

    pub fn used(&self) -> u32 {
        self.used
    }

    pub fn has_failed(&self) -> bool {
        self.failed
    }

    pub fn open_datagram_start(&self) -> u32 {
        self.open_datagram_start
    }

    pub fn completed_datagrams(&self) -> usize {
        self.completed_datagrams
    }

    pub fn completed_starts(&self) -> &[u32; RouteMaximumDatagrams] {
        &self.completed_starts
    }

    /// Bytes to publish: none once the reply failed.
    pub fn size(&self) -> u32 {
        if self.failed { 0 } else { self.used }
    }

    /// Datagrams to publish: none once failed or while empty, else the completed ones plus the
    /// open one.
    pub fn datagram_count(&self) -> u32 {
        if self.failed || self.used == 0 {
            return 0;
        }
        // completed_datagrams <= RouteMaximumDatagrams, so this fits and cannot overflow.
        self.completed_datagrams as u32 + 1
    }

    /// Start of datagram `index`; the open datagram's start at `completed_datagrams`, and the end
    /// of the reply past that. Read even for a failed reply, as the C++ allowed.
    pub fn datagram_offset(&self, index: u32) -> u32 {
        let completed = self.completed_datagrams as u32;
        match index.cmp(&completed) {
            core::cmp::Ordering::Less => self
                .completed_starts
                .get(index as usize)
                .copied()
                .unwrap_or(self.used),
            core::cmp::Ordering::Equal => self.open_datagram_start,
            core::cmp::Ordering::Greater => self.used,
        }
    }
}

/// Where encoded bytes go.
pub trait ReplySink {
    /// Stores `bytes` at `offset`; the encoder has already checked that they fit.
    fn store(&mut self, offset: u32, bytes: &[u8]);
}

/// The plan pass: computes the framing and touches nothing.
#[derive(Clone, Copy, Debug, Default)]
pub struct MeasuringSink;

impl ReplySink for MeasuringSink {
    fn store(&mut self, _offset: u32, _bytes: &[u8]) {}
}

/// The write pass: copies into the lent output, which it never reads (it may be uninitialized).
pub struct OutputSink<'output> {
    output: &'output mut [MaybeUninit<u8>],
}

impl<'output> OutputSink<'output> {
    pub fn new(output: &'output mut [MaybeUninit<u8>]) -> Self {
        Self { output }
    }
}

impl ReplySink for OutputSink<'_> {
    fn store(&mut self, offset: u32, bytes: &[u8]) {
        let start = offset as usize;
        let Some(end) = start.checked_add(bytes.len()) else {
            return;
        };
        // The encoder checked the capacity, which is this output's length, so the range is always
        // inside; one that is not is dropped rather than panicking.
        if let Some(target) = self.output.get_mut(start..end) {
            for (byte, &value) in target.iter_mut().zip(bytes) {
                byte.write(value);
            }
        }
    }
}

/// Where a message began, for [`MessageEncoder::finish_message`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MessageStart(u32);

/// Appends netlink messages to one reply.
pub struct MessageEncoder<Sink: ReplySink> {
    framing: ReplyFraming,
    capacity: u32,
    datagram_limit: u32,
    sink: Sink,
}

impl<Sink: ReplySink> MessageEncoder<Sink> {
    /// Continues `framing` in a reply of `capacity` bytes. A `datagram_limit` of 0 means
    /// [`RouteDatagramLimit`].
    pub fn new(framing: ReplyFraming, capacity: u32, datagram_limit: u32, sink: Sink) -> Self {
        let datagram_limit = if datagram_limit == 0 {
            RouteDatagramLimit
        } else {
            datagram_limit
        };
        Self {
            framing,
            capacity,
            datagram_limit,
            sink,
        }
    }

    pub fn framing(&self) -> ReplyFraming {
        self.framing
    }

    pub fn has_failed(&self) -> bool {
        self.framing.failed
    }

    /// Ends encoding and hands back the sink.
    pub fn into_sink(self) -> Sink {
        self.sink
    }

    /// Appends `bytes` whole, or fails the reply when they do not fit. Nothing is appended to a
    /// failed reply.
    pub fn append(&mut self, bytes: &[u8]) {
        let room = self.capacity.saturating_sub(self.framing.used);
        let length = u32::try_from(bytes.len())
            .ok()
            .filter(|&length| length <= room);
        let Some(length) = length.filter(|_| !self.framing.failed) else {
            self.framing.failed = true;
            return;
        };
        self.sink.store(self.framing.used, bytes);
        // length <= capacity - used, so this cannot overflow.
        self.framing.used += length;
    }

    fn append_attribute_header(&mut self, attribute_type: u16, length: u16) {
        let header = WireRecordBuilder::<{ AttributeHeaderBytes as usize }>::new()
            .u16(length)
            .u16(attribute_type)
            .build();
        self.append(&header);
    }

    fn append_attribute_padding(&mut self, payload_bytes: u16) {
        let padding = align_netlink(u32::from(payload_bytes)) - u64::from(payload_bytes);
        if let Some(zeros) = PaddingZeros.get(..padding as usize)
            && !zeros.is_empty()
        {
            self.append(zeros);
        }
    }

    /// One attribute: its header, `payload`, then zeros up to the alignment.
    pub fn append_attribute(&mut self, attribute_type: u16, payload: &[u8]) {
        let Ok(payload_bytes) = u16::try_from(payload.len()) else {
            self.framing.failed = true;
            return;
        };
        let Some(length) = payload_bytes.checked_add(AttributeHeaderBytes) else {
            self.framing.failed = true;
            return;
        };
        self.append_attribute_header(attribute_type, length);
        self.append(payload);
        self.append_attribute_padding(payload_bytes);
    }

    pub fn append_attribute_u8(&mut self, attribute_type: u16, value: u8) {
        self.append_attribute(attribute_type, &[value]);
    }

    pub fn append_attribute_u32(&mut self, attribute_type: u16, value: u32) {
        self.append_attribute(attribute_type, &value.to_ne_bytes());
    }

    /// Appends a header whose length [`finish_message`](Self::finish_message) fills in.
    pub fn begin_message(
        &mut self,
        message_type: u16,
        flags: u16,
        sequence: u32,
        port: u32,
    ) -> MessageStart {
        let start = MessageStart(self.framing.used);
        let header = MessageHeader {
            length: 0,
            message_type,
            flags,
            sequence,
            port,
        };
        self.append(&header.to_bytes());
        start
    }

    /// Stores the message's length, and opens a new datagram before it when the message pushed
    /// the open one past the limit. A reply that would need more datagrams than
    /// [`RouteMaximumDatagrams`] fails.
    pub fn finish_message(&mut self, start: MessageStart) {
        if self.framing.failed {
            return;
        }
        let MessageStart(start) = start;
        let length = self.framing.used.saturating_sub(start);
        self.sink.store(start, &length.to_ne_bytes());
        let framing = &mut self.framing;
        let open_bytes = framing.used.saturating_sub(framing.open_datagram_start);
        if start > framing.open_datagram_start && open_bytes > self.datagram_limit {
            let Some(slot) = framing
                .completed_starts
                .get_mut(framing.completed_datagrams)
            else {
                framing.failed = true;
                return;
            };
            *slot = framing.open_datagram_start;
            framing.completed_datagrams += 1;
            framing.open_datagram_start = start;
        }
    }

    /// NLMSG_ERROR answering `request` with `code` (0 acknowledges). It carries only the
    /// request's header. Its length is in the header from the start, as the C++ wrote it.
    pub fn error_message(&mut self, request: &MessageHeader, code: i32, port: u32) {
        let header = MessageHeader {
            length: ErrorMessageBytes,
            message_type: ErrorMessageType,
            flags: CappedErrorFlag,
            sequence: request.sequence,
            port,
        };
        let start = MessageStart(self.framing.used);
        self.append(&header.to_bytes());
        self.append(&code.to_ne_bytes());
        self.append(&request.to_bytes());
        self.finish_message(start);
    }

    /// NLMSG_DONE, ending a multi-part dump.
    pub fn done_message(&mut self, sequence: u32, port: u32) {
        /// A done message's payload is one zero status.
        const DoneStatus: i32 = 0;
        let start = self.begin_message(DoneMessageType, MultipartFlag, sequence, port);
        self.append(&DoneStatus.to_ne_bytes());
        self.finish_message(start);
    }
}

/// A sink for tests that keeps every store, so they can read back what an output would hold.
#[cfg(test)]
pub mod test_support {
    use super::ReplySink;
    use alloc::vec::Vec;

    /// Bytes never stored read as this.
    pub const Unwritten: u8 = 0xee;

    #[derive(Default)]
    pub struct RecordingSink {
        pub bytes: Vec<u8>,
    }

    impl ReplySink for RecordingSink {
        fn store(&mut self, offset: u32, bytes: &[u8]) {
            let end = offset as usize + bytes.len();
            if self.bytes.len() < end {
                self.bytes.resize(end, Unwritten);
            }
            self.bytes[offset as usize..end].copy_from_slice(bytes);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::test_support::RecordingSink;
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    fn encoder(capacity: u32, limit: u32) -> MessageEncoder<RecordingSink> {
        MessageEncoder::new(
            ReplyFraming::empty(),
            capacity,
            limit,
            RecordingSink::default(),
        )
    }

    #[test]
    fn align_netlink_rounds_up_without_wrapping() {
        assert_eq!(align_netlink(0), 0);
        assert_eq!(align_netlink(1), 4);
        assert_eq!(align_netlink(4), 4);
        assert_eq!(align_netlink(5), 8);
        assert_eq!(align_netlink(u32::MAX), 1 << 32);
    }

    #[test]
    fn empty_framing_publishes_nothing() {
        let framing = ReplyFraming::empty();
        assert_eq!(framing, ReplyFraming::default());
        assert_eq!(framing.size(), 0);
        assert_eq!(framing.datagram_count(), 0);
        assert_eq!(framing.datagram_offset(0), 0);
        assert_eq!(framing.datagram_offset(5), 0);
        assert!(!framing.has_failed());
        assert_eq!(framing.used(), 0);
        assert_eq!(framing.open_datagram_start(), 0);
        assert_eq!(framing.completed_datagrams(), 0);
        assert_eq!(framing.completed_starts(), &[0; RouteMaximumDatagrams]);
    }

    #[test]
    fn resume_accepts_produced_framing_and_refuses_impossible_framing() {
        let mut starts = [0; RouteMaximumDatagrams];
        starts[0] = 0;
        starts[1] = 40;
        starts[2] = 999;
        let framing = ReplyFraming::resume(100, false, 60, 2, &starts, 200).unwrap_or_default();
        assert_eq!(framing.used(), 100);
        assert_eq!(framing.completed_datagrams(), 2);
        // Entries past the completed count are not kept.
        assert_eq!(framing.completed_starts()[2], 0);
        assert_eq!(framing.datagram_count(), 3);
        assert_eq!(framing.datagram_offset(1), 40);
        assert_eq!(framing.datagram_offset(2), 60);
        assert_eq!(framing.datagram_offset(3), 100);
        assert_eq!(
            ReplyFraming::resume(201, false, 0, 0, &starts, 200),
            Err(ReplyFramingError::UsedPastCapacity)
        );
        assert_eq!(
            ReplyFraming::resume(10, false, 11, 0, &starts, 200),
            Err(ReplyFramingError::OpenDatagramPastUsed)
        );
        assert_eq!(
            ReplyFraming::resume(10, false, 0, 33, &starts, 200),
            Err(ReplyFramingError::TooManyDatagrams)
        );
        assert_eq!(
            ReplyFraming::resume(100, false, 30, 2, &starts, 200),
            Err(ReplyFramingError::StartsOutOfOrder)
        );
        let mut backwards = [0; RouteMaximumDatagrams];
        backwards[0] = 20;
        backwards[1] = 10;
        assert_eq!(
            ReplyFraming::resume(100, false, 60, 2, &backwards, 200),
            Err(ReplyFramingError::StartsOutOfOrder)
        );
        let failed = ReplyFraming::resume(8, true, 0, 0, &starts, 8).unwrap_or_default();
        assert!(failed.has_failed());
        assert_eq!(failed.size(), 0);
        assert_eq!(failed.datagram_count(), 0);
        assert_eq!(failed.datagram_offset(1), 8);
    }

    #[test]
    fn append_writes_whole_or_fails_for_good() {
        let mut encoder = encoder(6, 0);
        encoder.append(&[1, 2, 3, 4]);
        encoder.append(&[]);
        assert_eq!(encoder.framing().used(), 4);
        encoder.append(&[5, 6, 7]);
        assert!(encoder.has_failed());
        assert_eq!(encoder.framing().used(), 4);
        // Even something that would fit is ignored once failed.
        encoder.append(&[8]);
        assert_eq!(encoder.framing().used(), 4);
        assert_eq!(encoder.sink.bytes, vec![1, 2, 3, 4]);
    }

    #[test]
    fn attributes_carry_header_payload_and_padding() {
        let mut encoder = encoder(64, 0);
        encoder.append_attribute(3, b"lo\0");
        encoder.append_attribute_u8(16, 6);
        encoder.append_attribute_u32(4, 1500);
        encoder.append_attribute(1, &[]);
        let mut expected = Vec::new();
        expected.extend_from_slice(&7u16.to_ne_bytes());
        expected.extend_from_slice(&3u16.to_ne_bytes());
        expected.extend_from_slice(b"lo\0\0");
        expected.extend_from_slice(&5u16.to_ne_bytes());
        expected.extend_from_slice(&16u16.to_ne_bytes());
        expected.extend_from_slice(&[6, 0, 0, 0]);
        expected.extend_from_slice(&8u16.to_ne_bytes());
        expected.extend_from_slice(&4u16.to_ne_bytes());
        expected.extend_from_slice(&1500u32.to_ne_bytes());
        expected.extend_from_slice(&4u16.to_ne_bytes());
        expected.extend_from_slice(&1u16.to_ne_bytes());
        assert_eq!(encoder.sink.bytes, expected);
        assert!(!encoder.has_failed());
    }

    #[test]
    fn attribute_padding_that_does_not_fit_fails_after_the_payload() {
        let mut encoder = encoder(7, 0);
        encoder.append_attribute(3, &[9, 9, 9]);
        assert!(encoder.has_failed());
        assert_eq!(encoder.framing().used(), 7);
    }

    #[test]
    fn oversized_attribute_fails_the_reply() {
        let maximum_payload = usize::from(u16::MAX - AttributeHeaderBytes);
        for length in maximum_payload + 1..=usize::from(u16::MAX) + 1 {
            let mut encoder = encoder(u32::MAX, 0);
            let payload = vec![0u8; length];
            encoder.append_attribute(1, &payload);
            assert!(encoder.has_failed());
            assert_eq!(encoder.framing().used(), 0);
            assert!(encoder.sink.bytes.is_empty());
        }
    }

    #[test]
    fn maximum_attribute_length_includes_header_and_padding() {
        let mut encoder = encoder(u32::MAX, 0);
        let payload = vec![0xa5; usize::from(u16::MAX - AttributeHeaderBytes)];
        encoder.append_attribute(1, &payload);
        assert!(!encoder.has_failed());
        assert_eq!(encoder.framing().used(), u32::from(u16::MAX) + 1);
        assert_eq!(&encoder.sink.bytes[..2], &u16::MAX.to_ne_bytes());
        assert_eq!(&encoder.sink.bytes[4..4 + payload.len()], &payload);
        assert_eq!(encoder.sink.bytes.last(), Some(&0));
    }

    #[test]
    fn begin_and_finish_fill_in_the_length() {
        let mut encoder = encoder(64, 0);
        let start = encoder.begin_message(24, 2, 7, 9);
        encoder.append(&[1, 2, 3, 4]);
        encoder.finish_message(start);
        let header = MessageHeader::read(&encoder.sink.bytes).unwrap_or_default();
        assert_eq!(
            header,
            MessageHeader {
                length: 20,
                message_type: 24,
                flags: 2,
                sequence: 7,
                port: 9
            }
        );
        assert_eq!(encoder.framing().datagram_count(), 1);
    }

    #[test]
    fn finish_on_a_failed_reply_writes_nothing() {
        let mut encoder = encoder(18, 0);
        let start = encoder.begin_message(24, 0, 0, 0);
        encoder.append(&[1, 2, 3]);
        encoder.finish_message(start);
        assert!(encoder.has_failed());
        // The header's length stays 0: finish stored nothing.
        assert_eq!(encoder.sink.bytes[0..4], [0, 0, 0, 0]);
    }

    #[test]
    fn a_message_past_the_limit_opens_the_next_datagram() {
        let mut encoder = encoder(256, 20);
        for _ in 0..3 {
            let start = encoder.begin_message(24, 0, 0, 0);
            encoder.append(&[0; 8]);
            encoder.finish_message(start);
        }
        let framing = encoder.framing();
        // The first message alone (24 bytes) is over the limit but never splits.
        assert_eq!(framing.datagram_count(), 3);
        assert_eq!(framing.datagram_offset(0), 0);
        assert_eq!(framing.datagram_offset(1), 24);
        assert_eq!(framing.datagram_offset(2), 48);
        assert_eq!(framing.datagram_offset(3), 72);
        assert_eq!(framing.size(), 72);
    }

    #[test]
    fn running_out_of_datagrams_fails_the_reply() {
        let mut encoder = encoder(4096, 1);
        for _ in 0..=RouteMaximumDatagrams {
            let start = encoder.begin_message(24, 0, 0, 0);
            encoder.finish_message(start);
        }
        assert!(!encoder.has_failed());
        assert_eq!(
            encoder.framing().datagram_count(),
            RouteMaximumDatagrams as u32 + 1
        );
        let start = encoder.begin_message(24, 0, 0, 0);
        encoder.finish_message(start);
        assert!(encoder.has_failed());
        assert_eq!(encoder.framing().datagram_count(), 0);
    }

    #[test]
    fn a_zero_limit_means_the_default() {
        let mut encoder = encoder(8192, 0);
        for _ in 0..2 {
            let start = encoder.begin_message(24, 0, 0, 0);
            encoder.append(&[0; 3000]);
            encoder.finish_message(start);
        }
        assert_eq!(encoder.framing().datagram_count(), 2);
        assert_eq!(encoder.framing().datagram_offset(1), 3016);
    }

    #[test]
    fn error_message_copies_the_request_header() {
        let request = MessageHeader {
            length: 99,
            message_type: 18,
            flags: 1,
            sequence: 5,
            port: 777,
        };
        let mut encoder = encoder(64, 0);
        encoder.error_message(&request, -22, 12345);
        let bytes = &encoder.sink.bytes;
        assert_eq!(bytes.len(), 36);
        assert_eq!(
            MessageHeader::read(bytes).unwrap_or_default(),
            MessageHeader {
                length: 36,
                message_type: ErrorMessageType,
                flags: CappedErrorFlag,
                sequence: 5,
                port: 12345
            }
        );
        assert_eq!(bytes[16..20], (-22i32).to_ne_bytes());
        assert_eq!(bytes[20..36], request.to_bytes());
    }

    #[test]
    fn a_short_error_leaves_only_its_presized_header() {
        let mut encoder = encoder(16, 0);
        encoder.error_message(&MessageHeader::default(), -22, 0);
        assert!(encoder.has_failed());
        assert_eq!(encoder.sink.bytes[0..4], 36u32.to_ne_bytes());
    }

    #[test]
    fn done_message_is_multipart_with_zero_status() {
        let mut encoder = encoder(64, 0);
        encoder.done_message(8, 3);
        let bytes = &encoder.sink.bytes;
        assert_eq!(
            MessageHeader::read(bytes).unwrap_or_default(),
            MessageHeader {
                length: 20,
                message_type: DoneMessageType,
                flags: MultipartFlag,
                sequence: 8,
                port: 3
            }
        );
        assert_eq!(bytes[16..20], [0, 0, 0, 0]);
    }

    #[test]
    fn measuring_sink_stores_nothing_and_output_sink_drops_out_of_range_stores() {
        MeasuringSink.store(0, &[1, 2]);
        // Shape only: safe code cannot read MaybeUninit back, so the bytes OutputSink writes are
        // checked by parity_netlink_route against the C++; here, in and out of range stores
        // neither panic nor reach past the slice.
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 4];
        let mut sink = OutputSink::new(&mut storage);
        sink.store(1, &[1, 2]);
        sink.store(3, &[7, 7]);
        sink.store(u32::MAX, &[7]);
        assert_eq!(storage.len(), 4);
    }
}
