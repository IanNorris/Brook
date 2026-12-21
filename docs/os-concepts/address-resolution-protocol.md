# Address resolution protocol (ARP)

ARP translates an IPv4 address on a local link into the link-layer address needed to deliver an Ethernet frame. A machine broadcasts a request for the local IPv4 destination and a neighbor can reply with its Ethernet address. An IPv4 destination beyond the local subnet is reached through the next-hop router, whose address is resolved on the local link.

## Why an OS cares

A transmit path cannot send a normal Ethernet frame to an unresolved neighbor. Brook keeps a small bounded queue of frames awaiting resolution, requests the mapping, then fills the Ethernet destination address when returning ready frames to the transmit path. A receive-path reply can complete resolution without the transmit path blocking.

## Protocol and neighbor table

RFC 826 describes the hardware/protocol address types, address widths, operation (request or reply), sender addresses and target addresses. Brook's IPv4 Ethernet implementation learns mappings in `net.cpp`; the table is a pure state machine with no packet parsing or device access.

The table has three states.

- Free entries can be used for a new mapping.
- Incomplete entries await a mapping, with a bounded number of timed probes. Exhaustion drops their queued frames and releases the entry.
- Valid entries supply a MAC. After the refresh interval, a lookup may probe while continuing to use the old MAC. An unanswered refresh eventually restarts resolution.

Receiving a mapping confirms an existing neighbor. The caller determines whether an absent mapping may be created. When the table is full, allocation evicts the least recently active valid neighbor or the oldest unresolved neighbor according to the unresolved-share limit. Pending frames have both a per-neighbor cap and a global cap. Ready frames are returned in sequence order; an insufficient output buffer leaves the pending frame available.

## Ownership and timing

The caller holds `g_arpLock` while reading or changing the table. The Rust port lends the constant-initialized C++ state block under that lock for one call at a time and does no allocation, I/O, sleeping or locking. Timing inputs stay in C++ and are passed by value. The original host-test shape and the kernel shape are selected by the C++ template; unsupported shapes fail compilation.

`ForEach` yields a single by-value entry view at a time from Rust, preserving physical entry order and allowing the C++ callable to run under the caller lock after each Rust borrow has ended. It follows the scoped boundary decisions in [Brook locking](../brook/locking.md) and the step-oriented iteration convention of task #123. The C++ stats mirror receives the authoritative Rust counters after every accepted mutation, preserving the existing const-reference surface. A refused mutation fails closed before publishing any result: the shipping kernel logs a panic and the hosted test build aborts. Ordinary unsuccessful neighbor operations retain their existing return values.

## References

- [RFC 826, Ethernet address resolution](https://www.rfc-editor.org/rfc/rfc826)
- [C++ table](../../src/kernel/src/arp_neighbor.h) and [Rust table](../../rust/kernel/src/networking/address_resolution/ArpNeighborTable.rs)
- [C++ facade](../../src/kernel/src/rust_facade/ArpNeighbor.h) and [unsafe policy](../brook/unsafe-policy.md#7-stateful-c-classes-state-block-and-value-state-facades)
