//! IPv4 neighbor resolution and bounded pending frames. The C++ caller owns
//! storage and serializes every method. No allocation, I/O or locks here.
//! Concepts: docs/os-concepts/address-resolution-protocol.md.
#![forbid(unsafe_code)]

use core::marker::PhantomData;
use core::mem::MaybeUninit;

use crate::networking::netlink::NetlinkRouteInterface::{HardwareAddressBytes, Ipv4Address};
use brook_shared::units::Milliseconds::Milliseconds;

pub const ArpSmallCapacity: usize = 8;
pub const ArpSmallQueueSlots: usize = 6;
pub const ArpSmallPerNeighbor: usize = 3;
pub const ArpSmallFrameMax: usize = 64;
pub const ArpLargeCapacity: usize = 64;
pub const ArpLargeQueueSlots: usize = 16;
pub const ArpLargePerNeighbor: usize = 4;
pub const ArpLargeFrameMax: usize = 1514;

// Selectors travel by value across the C++ facade. Markers keep zero storage
// empty and distinguish the two shapes when a mutation binds the table.
pub const ArpSmallShapeSelector: u8 = 0;
pub const ArpLargeShapeSelector: u8 = 1;
pub const ArpUnboundShapeMarker: u8 = 0;
pub const ArpSmallShapeMarker: u8 = 1;
pub const ArpLargeShapeMarker: u8 = 2;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ArpNeighborTiming {
    pub retry: Milliseconds,
    pub max_probes: u32,
    pub refresh: Milliseconds,
}

const DefaultRetry: Milliseconds = Milliseconds::new(500);
const DefaultMaxProbes: u32 = 3;
const DefaultRefresh: Milliseconds = Milliseconds::new(60000);
const ZeroTime: Milliseconds = Milliseconds::new(0);

impl ArpNeighborTiming {
    fn retry(self) -> Milliseconds {
        if self.retry == ZeroTime {
            DefaultRetry
        } else {
            self.retry
        }
    }
    fn max_probes(self) -> u32 {
        if self.max_probes == 0 {
            DefaultMaxProbes
        } else {
            self.max_probes
        }
    }
    fn refresh(self) -> Milliseconds {
        if self.refresh == ZeroTime {
            DefaultRefresh
        } else {
            self.refresh
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ArpNeighborStats {
    pub requests: u64,
    pub refresh_probes: u64,
    pub resolved: u64,
    pub created: u64,
    pub updated: u64,
    pub mac_changes: u64,
    pub failures: u64,
    pub refresh_failures: u64,
    pub evictions: u64,
    pub queued: u64,
    pub queue_drops: u64,
    pub fail_drops: u64,
    pub released: u64,
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ArpNeighborState {
    Free = 0,
    Incomplete = 1,
    Valid = 2,
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ArpNeighborResult {
    Found = 0,
    Pending = 1,
    Failed = 2,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ArpLookup {
    pub result: ArpNeighborResult,
    pub send_request: bool,
    pub mac: [u8; HardwareAddressBytes],
}

impl ArpLookup {
    pub const fn failed() -> Self {
        Self {
            result: ArpNeighborResult::Failed,
            send_request: false,
            mac: [0; HardwareAddressBytes],
        }
    }
    fn pending() -> Self {
        Self {
            result: ArpNeighborResult::Pending,
            send_request: false,
            mac: [0; HardwareAddressBytes],
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ArpEntryView {
    pub ip: u32,
    pub state: ArpNeighborState,
    pub mac: [u8; HardwareAddressBytes],
    pub probes: u32,
    pub confirmed: Milliseconds,
    pub used: Milliseconds,
    pub queued: u32,
}

impl ArpEntryView {
    pub const fn empty() -> Self {
        Self {
            ip: 0,
            state: ArpNeighborState::Free,
            mac: [0; HardwareAddressBytes],
            probes: 0,
            confirmed: ZeroTime,
            used: ZeroTime,
            queued: 0,
        }
    }
}

/// A stable C++ context token, stored and returned unchanged, never dereferenced.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct OpaqueContext(usize);

#[repr(C)]
#[derive(Clone, Copy)]
struct Entry {
    state: ArpNeighborState,
    ip: Ipv4Address,
    mac: [u8; HardwareAddressBytes],
    probes: u32,
    confirmed: Milliseconds,
    used: Milliseconds,
    next_probe: Milliseconds,
    started: Milliseconds,
}

impl Entry {
    const Empty: Self = Self {
        state: ArpNeighborState::Free,
        ip: Ipv4Address::Unspecified,
        mac: [0; HardwareAddressBytes],
        probes: 0,
        confirmed: ZeroTime,
        used: ZeroTime,
        next_probe: ZeroTime,
        started: ZeroTime,
    };
    fn activity(&self) -> Milliseconds {
        self.used.max(self.confirmed)
    }
    fn restart(&mut self, now: Milliseconds) {
        self.state = ArpNeighborState::Incomplete;
        self.probes = 0;
        self.next_probe = now;
        self.started = now;
    }
    fn probe(&mut self, now: Milliseconds, timing: ArpNeighborTiming) {
        self.probes = self.probes.wrapping_add(1);
        self.next_probe = Milliseconds::new(now.get().wrapping_add(timing.retry().get()));
    }
}

#[repr(C)]
struct FrameSlot<const FRAME: usize> {
    used: bool,
    ip: Ipv4Address,
    context: OpaqueContext,
    length: u32,
    sequence: u64,
    frame: [u8; FRAME],
}

#[repr(C)]
pub struct ArpTable {
    entries: [Entry; ArpLargeCapacity],
    slots: [FrameSlot<ArpLargeFrameMax>; ArpLargeQueueSlots],
    sequence: u64,
    cursor: u32,
    stats: ArpNeighborStats,
    shape_marker: u8,
    not_send: PhantomData<*mut ()>,
}

/// The live kernel and the existing host fixture are the only instantiated
/// C++ shapes. Keep the concrete state bounded by the shipping shape; only
/// the selected prefix of each array is used, including for eviction.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ArpShape {
    Small,
    Large,
}

impl ArpShape {
    pub fn from_selector(selector: u8) -> Option<Self> {
        match selector {
            ArpSmallShapeSelector => Some(Self::Small),
            ArpLargeShapeSelector => Some(Self::Large),
            _ => None,
        }
    }
    fn marker(self) -> u8 {
        match self {
            Self::Small => ArpSmallShapeMarker,
            Self::Large => ArpLargeShapeMarker,
        }
    }
    fn capacity(self) -> usize {
        match self {
            Self::Small => ArpSmallCapacity,
            Self::Large => ArpLargeCapacity,
        }
    }
    fn slots(self) -> usize {
        match self {
            Self::Small => ArpSmallQueueSlots,
            Self::Large => ArpLargeQueueSlots,
        }
    }
    fn per_neighbor(self) -> usize {
        match self {
            Self::Small => ArpSmallPerNeighbor,
            Self::Large => ArpLargePerNeighbor,
        }
    }
    fn frame_max(self) -> usize {
        match self {
            Self::Small => ArpSmallFrameMax,
            Self::Large => ArpLargeFrameMax,
        }
    }
}

impl ArpTable {
    pub fn matches_shape(&self, shape: ArpShape) -> bool {
        self.shape_marker == ArpUnboundShapeMarker || self.shape_marker == shape.marker()
    }
    pub fn bind_shape(&mut self, shape: ArpShape) -> bool {
        if !self.matches_shape(shape) {
            return false;
        }
        self.shape_marker = shape.marker();
        true
    }
    fn find(&self, shape: ArpShape, ip: Ipv4Address) -> Option<usize> {
        self.entries[..shape.capacity()]
            .iter()
            .position(|entry| entry.state != ArpNeighborState::Free && entry.ip == ip)
    }

    fn release(&mut self, shape: ArpShape, index: usize) {
        let ip = self.entries[index].ip;
        for slot in &mut self.slots[..shape.slots()] {
            if slot.used && slot.ip == ip {
                slot.used = false;
                self.stats.fail_drops = self.stats.fail_drops.wrapping_add(1);
            }
        }
        self.entries[index] = Entry::Empty;
    }

    fn allocate(&mut self, shape: ArpShape, ip: Ipv4Address, now: Milliseconds) -> Option<usize> {
        let mut victim = None;
        let mut oldest_valid: Option<usize> = None;
        let mut oldest_incomplete: Option<usize> = None;
        let mut incomplete_count = 0;
        for (index, entry) in self.entries[..shape.capacity()].iter().enumerate() {
            match entry.state {
                ArpNeighborState::Free => {
                    victim = Some(index);
                    break;
                }
                ArpNeighborState::Valid => {
                    if oldest_valid
                        .is_none_or(|old| entry.activity() < self.entries[old].activity())
                    {
                        oldest_valid = Some(index);
                    }
                }
                ArpNeighborState::Incomplete => {
                    incomplete_count += 1;
                    if oldest_incomplete.is_none_or(|old| entry.started < self.entries[old].started)
                    {
                        oldest_incomplete = Some(index);
                    }
                }
            }
        }
        let index = victim.or_else(|| {
            if incomplete_count >= shape.capacity() / 2 || oldest_valid.is_none() {
                oldest_incomplete.or(oldest_valid)
            } else {
                oldest_valid
            }
        })?;
        if self.entries[index].state != ArpNeighborState::Free {
            self.stats.evictions = self.stats.evictions.wrapping_add(1);
            self.release(shape, index);
        }
        let entry = &mut self.entries[index];
        entry.ip = ip;
        entry.used = now;
        entry.confirmed = ZeroTime;
        entry.started = now;
        Some(index)
    }

    pub fn resolve(
        &mut self,
        shape: ArpShape,
        ip: Ipv4Address,
        now: Milliseconds,
        create: bool,
        timing: ArpNeighborTiming,
    ) -> ArpLookup {
        let mut result = ArpLookup::pending();
        let index = match self.find(shape, ip) {
            Some(index) => index,
            None if create => {
                let Some(index) = self.allocate(shape, ip, now) else {
                    return ArpLookup::failed();
                };
                self.entries[index].restart(now);
                index
            }
            None => return ArpLookup::failed(),
        };
        let entry = &mut self.entries[index];
        if entry.state == ArpNeighborState::Valid {
            entry.used = now;
            if now.get().wrapping_sub(entry.confirmed.get()) < timing.refresh().get() {
                result.mac = entry.mac;
                result.result = ArpNeighborResult::Found;
                return result;
            }
            if entry.probes >= timing.max_probes() && now >= entry.next_probe {
                self.stats.refresh_failures = self.stats.refresh_failures.wrapping_add(1);
                entry.restart(now);
            } else {
                result.mac = entry.mac;
                result.result = ArpNeighborResult::Found;
                if now >= entry.next_probe && entry.probes < timing.max_probes() {
                    entry.probe(now, timing);
                    result.send_request = true;
                    self.stats.refresh_probes = self.stats.refresh_probes.wrapping_add(1);
                }
                return result;
            }
        }
        if entry.probes >= timing.max_probes() && now >= entry.next_probe {
            self.stats.failures = self.stats.failures.wrapping_add(1);
            self.release(shape, index);
            return ArpLookup::failed();
        }
        if now >= entry.next_probe {
            entry.probe(now, timing);
            result.send_request = true;
            self.stats.requests = self.stats.requests.wrapping_add(1);
        }
        result
    }

    pub fn resolve_or_queue(
        &mut self,
        shape: ArpShape,
        ip: Ipv4Address,
        now: Milliseconds,
        frame: &[u8],
        context: usize,
        timing: ArpNeighborTiming,
    ) -> ArpLookup {
        let mut result = self.resolve(shape, ip, now, true, timing);
        if result.result == ArpNeighborResult::Failed {
            result = self.resolve(shape, ip, now, true, timing);
        }
        if result.result != ArpNeighborResult::Pending {
            return result;
        }
        if frame.len() < HardwareAddressBytes || frame.len() > shape.frame_max() {
            self.stats.queue_drops = self.stats.queue_drops.wrapping_add(1);
            return result;
        }
        let mut mine = 0;
        let mut oldest_mine: Option<usize> = None;
        let mut oldest: Option<usize> = None;
        let mut free = None;
        for (index, slot) in self.slots[..shape.slots()].iter().enumerate() {
            if !slot.used {
                if free.is_none() {
                    free = Some(index);
                }
                continue;
            }
            if oldest.is_none_or(|old| slot.sequence < self.slots[old].sequence) {
                oldest = Some(index);
            }
            if slot.ip == ip {
                mine += 1;
                if oldest_mine.is_none_or(|old| slot.sequence < self.slots[old].sequence) {
                    oldest_mine = Some(index);
                }
            }
        }
        let target = if mine >= shape.per_neighbor() {
            oldest_mine
        } else {
            free.or(oldest)
        };
        let Some(index) = target else { return result };
        let slot = &mut self.slots[index];
        if slot.used {
            self.stats.queue_drops = self.stats.queue_drops.wrapping_add(1);
        }
        slot.used = true;
        slot.ip = ip;
        slot.context = OpaqueContext(context);
        slot.length = frame.len() as u32;
        self.sequence = self.sequence.wrapping_add(1);
        slot.sequence = self.sequence;
        slot.frame[..frame.len()].copy_from_slice(frame);
        self.stats.queued = self.stats.queued.wrapping_add(1);
        result
    }

    pub fn confirm(
        &mut self,
        shape: ArpShape,
        ip: Ipv4Address,
        mac: [u8; HardwareAddressBytes],
        now: Milliseconds,
        create: bool,
    ) -> bool {
        let index = match self.find(shape, ip) {
            Some(index) => {
                let entry = &self.entries[index];
                if entry.state == ArpNeighborState::Incomplete {
                    self.stats.resolved = self.stats.resolved.wrapping_add(1);
                } else {
                    self.stats.updated = self.stats.updated.wrapping_add(1);
                    if entry.mac != mac {
                        self.stats.mac_changes = self.stats.mac_changes.wrapping_add(1);
                    }
                }
                index
            }
            None if create => {
                let Some(index) = self.allocate(shape, ip, now) else {
                    return false;
                };
                self.stats.created = self.stats.created.wrapping_add(1);
                index
            }
            None => return false,
        };
        let entry = &mut self.entries[index];
        entry.state = ArpNeighborState::Valid;
        entry.mac = mac;
        entry.confirmed = now;
        entry.probes = 0;
        entry.next_probe = ZeroTime;
        true
    }

    pub fn pop_ready(
        &mut self,
        shape: ArpShape,
        output: &mut [MaybeUninit<u8>],
    ) -> Option<(u32, usize)> {
        let mut best: Option<(usize, usize)> = None;
        for (index, slot) in self.slots[..shape.slots()].iter().enumerate() {
            if !slot.used || best.is_some_and(|(old, _)| slot.sequence >= self.slots[old].sequence)
            {
                continue;
            }
            if let Some(entry_index) = self.find(shape, slot.ip)
                && self.entries[entry_index].state == ArpNeighborState::Valid
            {
                best = Some((index, entry_index));
            }
        }
        let (slot_index, entry_index) = best?;
        let slot = &mut self.slots[slot_index];
        let count = slot.length as usize;
        let destination = output.get_mut(..count)?;
        let frame = slot.frame.get(..count)?;
        for (byte, value) in destination.iter_mut().zip(frame) {
            byte.write(*value);
        }
        for (byte, value) in destination.iter_mut().zip(self.entries[entry_index].mac) {
            byte.write(value);
        }
        slot.used = false;
        self.stats.released = self.stats.released.wrapping_add(1);
        Some((slot.length, slot.context.0))
    }

    pub fn next_probe(
        &mut self,
        shape: ArpShape,
        now: Milliseconds,
        timing: ArpNeighborTiming,
    ) -> Option<Ipv4Address> {
        for offset in 0..shape.capacity() {
            let index = (self.cursor as usize + offset) % shape.capacity();
            let entry = &mut self.entries[index];
            if entry.state != ArpNeighborState::Incomplete {
                continue;
            }
            if entry.probes >= timing.max_probes() {
                if now >= entry.next_probe {
                    self.stats.failures = self.stats.failures.wrapping_add(1);
                    self.release(shape, index);
                }
                continue;
            }
            if now < entry.next_probe {
                continue;
            }
            entry.probe(now, timing);
            self.stats.requests = self.stats.requests.wrapping_add(1);
            self.cursor = ((index + 1) % shape.capacity()) as u32;
            return Some(entry.ip);
        }
        None
    }

    pub fn flush(&mut self, shape: ArpShape) {
        for index in 0..shape.capacity() {
            if self.entries[index].state != ArpNeighborState::Free {
                self.release(shape, index);
            }
        }
    }
    pub fn has(&self, shape: ArpShape, ip: Ipv4Address) -> ArpNeighborState {
        self.find(shape, ip)
            .map_or(ArpNeighborState::Free, |index| self.entries[index].state)
    }
    pub fn count(&self, shape: ArpShape) -> u32 {
        self.entries[..shape.capacity()]
            .iter()
            .filter(|entry| entry.state != ArpNeighborState::Free)
            .count() as u32
    }
    pub fn queued_frames(&self, shape: ArpShape) -> u32 {
        self.slots[..shape.slots()]
            .iter()
            .filter(|slot| slot.used)
            .count() as u32
    }
    pub fn stats(&self) -> ArpNeighborStats {
        self.stats
    }

    /// Return the next view and the cursor after it. The C++ callable runs
    /// only after this borrow ends, preserving slot order under the caller's lock.
    pub fn next_entry(&self, shape: ArpShape, cursor: u32) -> Option<(u32, ArpEntryView)> {
        let (index, entry) = self.entries[..shape.capacity()]
            .iter()
            .enumerate()
            .skip(cursor as usize)
            .find(|(_, entry)| entry.state != ArpNeighborState::Free)?;
        let queued = self.slots[..shape.slots()]
            .iter()
            .filter(|slot| slot.used && slot.ip == entry.ip)
            .count() as u32;
        Some((
            (index + 1) as u32,
            ArpEntryView {
                ip: entry.ip.network_order_word(),
                state: entry.state,
                mac: entry.mac,
                probes: entry.probes,
                confirmed: entry.confirmed,
                used: entry.used,
                queued,
            },
        ))
    }
}

// The host parity test hashes this canonical encoding of every private field,
// every slot's complete frame storage (including stale bytes), cursor and
// sequence. It deliberately omits Rust's boundary tag and shape marker.
#[cfg(not(target_os = "none"))]
impl ArpTable {
    pub fn snapshot(&self, shape: ArpShape, output: &mut [MaybeUninit<u8>]) -> bool {
        const EntryBytes: usize = 47;
        const SlotFixedBytes: usize = 25;
        const CountersBytes: usize = 12;
        let size = CountersBytes
            + shape.capacity() * EntryBytes
            + shape.slots() * (SlotFixedBytes + shape.frame_max());
        if output.len() != size {
            return false;
        }
        let mut remaining = output.iter_mut();
        let mut overflow = false;
        let mut append = |bytes: &[u8]| {
            for byte in bytes {
                if let Some(target) = remaining.next() {
                    target.write(*byte);
                } else {
                    overflow = true;
                }
            }
        };
        append(&self.sequence.to_le_bytes());
        append(&self.cursor.to_le_bytes());
        for entry in &self.entries[..shape.capacity()] {
            append(&[entry.state as u8]);
            append(&entry.ip.network_order_word().to_le_bytes());
            append(&entry.mac);
            append(&entry.probes.to_le_bytes());
            append(&entry.confirmed.get().to_le_bytes());
            append(&entry.used.get().to_le_bytes());
            append(&entry.next_probe.get().to_le_bytes());
            append(&entry.started.get().to_le_bytes());
        }
        for slot in &self.slots[..shape.slots()] {
            append(&[u8::from(slot.used)]);
            append(&slot.ip.network_order_word().to_le_bytes());
            append(&(slot.context.0 as u64).to_le_bytes());
            append(&slot.length.to_le_bytes());
            append(&slot.sequence.to_le_bytes());
            append(&slot.frame[..shape.frame_max()]);
        }
        !overflow && remaining.next().is_none()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::mem::{align_of, offset_of, size_of};

    fn table() -> ArpTable {
        ArpTable {
            entries: [Entry::Empty; ArpLargeCapacity],
            slots: core::array::from_fn(|_| FrameSlot {
                used: false,
                ip: Ipv4Address::Unspecified,
                context: OpaqueContext(0),
                length: 0,
                sequence: 0,
                frame: [0; ArpLargeFrameMax],
            }),
            sequence: 0,
            cursor: 0,
            stats: ArpNeighborStats::default(),
            shape_marker: ArpUnboundShapeMarker,
            not_send: PhantomData,
        }
    }

    fn ip(value: u32) -> Ipv4Address {
        Ipv4Address::from_network_order_word(value)
    }
    fn time(value: u64) -> Milliseconds {
        Milliseconds::new(value)
    }
    const Timing: ArpNeighborTiming = ArpNeighborTiming {
        retry: ZeroTime,
        max_probes: 0,
        refresh: ZeroTime,
    };
    const Mac: [u8; HardwareAddressBytes] = [2, 0, 0, 0, 0, 7];

    #[test]
    fn layout_revision_one_pins_every_field() {
        assert_eq!(size_of::<Entry>(), 56);
        assert_eq!(align_of::<Entry>(), 8);
        assert_eq!(
            [
                offset_of!(Entry, state),
                offset_of!(Entry, ip),
                offset_of!(Entry, mac),
                offset_of!(Entry, probes),
                offset_of!(Entry, confirmed),
                offset_of!(Entry, used),
                offset_of!(Entry, next_probe),
                offset_of!(Entry, started)
            ],
            [0, 4, 8, 16, 24, 32, 40, 48]
        );
        type Slot = FrameSlot<ArpLargeFrameMax>;
        assert_eq!(size_of::<Slot>(), 1552);
        assert_eq!(align_of::<Slot>(), 8);
        assert_eq!(
            [
                offset_of!(Slot, used),
                offset_of!(Slot, ip),
                offset_of!(Slot, context),
                offset_of!(Slot, length),
                offset_of!(Slot, sequence),
                offset_of!(Slot, frame)
            ],
            [0, 4, 8, 16, 24, 32]
        );
        assert_eq!(size_of::<ArpTable>(), 28544);
        assert_eq!(align_of::<ArpTable>(), 8);
        assert_eq!(
            [
                offset_of!(ArpTable, entries),
                offset_of!(ArpTable, slots),
                offset_of!(ArpTable, sequence),
                offset_of!(ArpTable, cursor),
                offset_of!(ArpTable, stats),
                offset_of!(ArpTable, shape_marker),
                offset_of!(ArpTable, not_send)
            ],
            [0, 3584, 28416, 28424, 28432, 28536, 28537]
        );
        assert_eq!(size_of::<ArpNeighborStats>(), 104);
        assert_eq!(
            [
                offset_of!(ArpNeighborStats, requests),
                offset_of!(ArpNeighborStats, refresh_probes),
                offset_of!(ArpNeighborStats, resolved),
                offset_of!(ArpNeighborStats, created),
                offset_of!(ArpNeighborStats, updated),
                offset_of!(ArpNeighborStats, mac_changes),
                offset_of!(ArpNeighborStats, failures),
                offset_of!(ArpNeighborStats, refresh_failures),
                offset_of!(ArpNeighborStats, evictions),
                offset_of!(ArpNeighborStats, queued),
                offset_of!(ArpNeighborStats, queue_drops),
                offset_of!(ArpNeighborStats, fail_drops),
                offset_of!(ArpNeighborStats, released)
            ],
            [0, 8, 16, 24, 32, 40, 48, 56, 64, 72, 80, 88, 96]
        );
    }

    #[test]
    fn empty_shapes_and_iteration() {
        assert_eq!(ArpShape::from_selector(0), Some(ArpShape::Small));
        assert_eq!(ArpShape::from_selector(1), Some(ArpShape::Large));
        assert_eq!(ArpShape::from_selector(2), None);
        for shape in [ArpShape::Small, ArpShape::Large] {
            let mut table = table();
            assert!(table.matches_shape(shape));
            assert!(table.bind_shape(shape));
            assert!(!table.bind_shape(if shape == ArpShape::Small {
                ArpShape::Large
            } else {
                ArpShape::Small
            }));
            assert_eq!(table.count(shape), 0);
            assert_eq!(table.queued_frames(shape), 0);
            assert_eq!(table.has(shape, ip(1)), ArpNeighborState::Free);
            assert_eq!(table.next_entry(shape, 0), None);
            assert_eq!(table.stats(), ArpNeighborStats::default());
            for value in 1..=shape.capacity() as u32 {
                assert!(table.confirm(shape, ip(value), Mac, time(value.into()), true));
            }
            assert_eq!(table.count(shape), shape.capacity() as u32);
            assert!(table.confirm(shape, ip(100), Mac, time(100), true));
            assert_eq!(table.has(shape, ip(1)), ArpNeighborState::Free);
            assert_eq!(table.stats().evictions, 1);
            let next = table.next_entry(shape, 0);
            assert!(next.is_some());
            if let Some((cursor, view)) = next {
                assert_eq!(cursor, 1);
                assert_eq!(view.ip, 100);
            }
            table.flush(shape);
            assert_eq!(table.count(shape), 0);
            assert_eq!(ArpEntryView::empty().state, ArpNeighborState::Free);
        }
    }

    #[test]
    fn queue_confirm_probe_and_release() {
        let mut table = table();
        let shape = ArpShape::Small;
        assert_eq!(
            table.resolve(shape, ip(7), time(0), false, Timing),
            ArpLookup::failed()
        );
        let frame = [0; ArpSmallFrameMax];
        for index in 0..4 {
            let lookup = table.resolve_or_queue(shape, ip(7), time(index), &frame, 9, Timing);
            assert_eq!(lookup.result, ArpNeighborResult::Pending);
        }
        assert_eq!(table.queued_frames(shape), 3);
        assert_eq!(table.stats().queue_drops, 1);
        let mut output = [MaybeUninit::uninit(); ArpSmallFrameMax];
        assert_eq!(table.pop_ready(shape, &mut output), None);
        assert_eq!(table.next_probe(shape, time(500), Timing), Some(ip(7)));
        assert!(table.confirm(shape, ip(7), Mac, time(600), false));
        assert_eq!(table.pop_ready(shape, &mut output[..5]), None);
        assert_eq!(
            table.pop_ready(shape, &mut output),
            Some((ArpSmallFrameMax as u32, 9))
        );
        assert_eq!(
            table.resolve(shape, ip(7), time(601), false, Timing).mac,
            Mac
        );
        assert!(
            table
                .resolve(shape, ip(7), time(60600), false, Timing)
                .send_request
        );
        table.flush(shape);
        assert_eq!(table.stats().fail_drops, 2);
        assert_eq!(table.count(shape), 0);
        assert_eq!(table.queued_frames(shape), 0);
        let mut snapshot = std::vec![MaybeUninit::uninit(); 922];
        assert!(table.snapshot(shape, &mut snapshot));
        assert!(!table.snapshot(shape, &mut snapshot[..1]));
    }

    #[test]
    fn a_frame_outside_the_shape_is_dropped_but_still_resolves() {
        for shape in [ArpShape::Small, ArpShape::Large] {
            for length in [0, HardwareAddressBytes - 1, shape.frame_max() + 1] {
                let mut table = table();
                let frame = std::vec![0; length];
                let lookup = table.resolve_or_queue(shape, ip(7), time(0), &frame, 9, Timing);
                assert!(lookup.send_request && lookup.result == ArpNeighborResult::Pending);
                assert_eq!(table.queued_frames(shape), 0, "{length}");
                assert_eq!(table.stats().queue_drops, 1);
            }
            let mut table = table();
            let longest = std::vec![0; shape.frame_max()];
            table.resolve_or_queue(shape, ip(7), time(0), &longest, 9, Timing);
            assert_eq!(table.queued_frames(shape), 1);
        }
    }
}
