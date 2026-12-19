# Netlink route messages

Status: filled in by #50 (netlink_route.h). The cutover is #62.

## What it is
NETLINK_ROUTE ("rtnetlink") is the socket protocol Linux userland uses to read and change network
interfaces, addresses and routes. A process opens `socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)`,
sends request messages with `sendmsg`, and reads reply messages back. It can also bind to
multicast groups (links, IPv4 addresses, IPv4 routes) and receive a message whenever one changes.

## Why an OS cares
Most programs never configure a network, but many read it through rtnetlink rather than through
`ioctl` or `/proc`: glibc `getifaddrs` dumps links and addresses, `ip address` and `ip route`
(iproute2) dump or query, and Chromium's AddressTrackerLinux dumps once and then listens to the
multicast groups to notice a network change. Sandboxes (Chromium's, `unshare -n`) also send the two
requests that bring up `lo` in a fresh network namespace. If the replies are malformed, or a dump
does not end properly, these programs hang, treat the network as offline, or abort.

Brook answers a read-only subset and multicasts link, address and route changes. The bytes of every
request come straight from an unprivileged process, so the reader treats them as hostile.

## Data layout or protocol
All structures are in host byte order with no padding; IPv4 addresses are four bytes in network
order.

**Messages.** Each message starts with a 16-byte `nlmsghdr`: total length (header included), type,
flags, sequence number, port. Messages in one datagram follow each other at 4-byte alignment
(NLMSG_ALIGN). A request carries NLM_F_REQUEST; a dump request also carries NLM_F_ROOT | NLM_F_MATCH
(together NLM_F_DUMP, 0x300). Replies copy the request's sequence number and carry the requesting
socket's port.

**Attributes.** After a message's fixed part (`ifinfomsg` for links, `ifaddrmsg` for addresses,
`rtmsg` for routes) come attributes, each a 4-byte `rtattr` (length including the header, type)
and its payload, padded to 4 bytes. The top two type bits are flags (nested, network byte order) and
are masked off when reading.

**What Brook answers.**

| Request | Reply |
|---|---|
| RTM_GETLINK, dump | one RTM_NEWLINK per interface, then NLMSG_DONE |
| RTM_GETLINK, single | the interface selected by `ifi_index` or, when that is 0, by IFLA_IFNAME; NLMSG_ERROR ENODEV when none matches, EINVAL with no selector |
| RTM_GETADDR, dump | one RTM_NEWADDR per interface with an IPv4 address (none for an IPv6 dump), then NLMSG_DONE |
| RTM_GETROUTE, dump | main-table routes (default via the gateway, connected subnet) of every interface, then local-table routes (loopback subnet, host route of each address), then NLMSG_DONE; just NLMSG_DONE for an IPv6 or packet dump |
| RTM_NEWLINK / RTM_NEWADDR | only the exact `lo` up / 127.0.0.1/8 requests a sandbox sends, from a process allowed to configure its private namespace: acknowledged (NLMSG_ERROR with code 0); EINVAL for any other change, EOPNOTSUPP without permission |
| anything else | NLMSG_ERROR: EOPNOTSUPP for other types or single address/route queries, EINVAL for an empty payload, EAFNOSUPPORT for an unknown dump family |

Error replies are "capped" (NLM_F_CAPPED): they carry the error code and the request's header, not
its payload. Notifications use the same link, address and route messages with port 0 and sequence
0, including RTM_DELADDR and RTM_DELROUTE for what went away.

**Datagrams.** A multi-part reply is split into datagrams of at most 3776 bytes (Linux
NLMSG_GOODSIZE on 4 KiB pages), each holding whole messages. A message that pushes its datagram
past the limit starts the next one; a reply needing more than 32 datagrams fails.

**Batches.** One `sendmsg` may hold several requests. Every request is framed and answered before
anything is queued: a message whose length is shorter than a header, longer than what is left, or
without NLM_F_REQUEST ends the batch with EINVAL, and a reply that does not fit ends it with ENOBUFS.
Only a fully answered batch is published.

## Pitfalls
- **Never publish a truncated dump.** glibc and Chromium receive with 4096-byte buffers and treat
  MSG_TRUNC, or a dump without NLMSG_DONE, as failure. Brook fails the whole reply instead of
  sending part of it.
- **Lengths come from userspace.** A request's length and each attribute's length are checked
  against the bytes actually present before anything is read; an attribute walk stops at the first
  impossible length rather than skipping it.
- **Interface names.** IFLA_IFNAME and IFA_LABEL carry the name and its NUL (at most 15 bytes plus
  the NUL). A name selector matches only up to its own NUL, and the interface's name must end there.
- **Prefix lengths.** Brook counts the set bits of the netmask, wherever they are; it never assumed
  a contiguous mask.
- **The reply buffer may be uninitialized.** The Rust port plans each reply without writing, and
  writes only when the plan did not fail, so a failed reply leaves the buffer as it was.

## References
- Brook code: `rust/kernel/src/networking/netlink/` (NetlinkMessageEncoder.rs framing and
  attributes, NetlinkRouteRequest.rs request reading, NetlinkLoopbackSetup.rs, NetlinkRouteMessages.rs,
  NetlinkRouteReply.rs), exported by `rust/kernel/src/exports/NetlinkRouteExports.rs`; the C++
  original `src/kernel/src/netlink_route.h`, its facade `src/kernel/src/rust_facade/NetlinkRoute.h`;
  callers `src/kernel/src/syscall_netlink.inc` and `syscall_socket.cpp`.
- Specification: Linux `netlink(7)` and `rtnetlink(7)` man pages; the headers `linux/netlink.h`,
  `linux/rtnetlink.h`, `linux/if_link.h` and `linux/if_addr.h`.
