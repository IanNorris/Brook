#pragma once
// C++ facade for the NETLINK_ROUTE reply builder, implemented in Rust
// (rust/kernel/src/networking/netlink/, exports in exports/NetlinkRouteExports.rs). Until the
// cutover the C++ original in netlink_route.h stays, so the facade lives in brook::rust_facade;
// the cutover deletes the original class body and adds `using rust_facade::RouteReply;` to
// namespace brook.
//
// Same public surface as brook::RouteReply. The reply's state (bytes used, failed, datagram
// framing) is a plain BrookRustRouteReplyProgress member that each export takes and returns by
// value, so this class stays copyable like the original and holds no Rust-owned bytes. The caller's
// buffer is lent on every call, never stored on the Rust side.
//
// Contract (each pointer export's # Safety): `bytes` is one live buffer of `capacity` bytes that
// the caller owns and nobody else touches during a call; it may be uninitialized. A build's
// request batch is readable for `length` bytes, does not overlap the reply (Rust also checks the
// ranges) and is not written during the call.
//
// Declared deviations from the original, both invisible to its callers (syscall_netlink.inc,
// syscall_socket.cpp), which publish only size() bytes and datagramCount() datagrams, both 0 for a
// failed reply:
//   D1  a failed reply leaves the buffer as it found it. The original had written a prefix of the
//       reply before it ran out of room.
//   D2  a refused call fails the reply: a build with more than BrookRustRouteReplyMaximumInterfaces
//       interfaces (callers pass at most NET_MAX_IFS + 1 = 5), or a request batch overlapping the
//       reply (callers use separate allocations). The original handled both.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "netlink_route.h"

namespace brook::rust_facade {

static_assert(BrookRustRouteMaximumDatagrams == RouteMaxDatagrams, "datagram cap differs between C++ and Rust");
static_assert(BrookRustRouteDatagramLimit == RouteDatagramLimit, "datagram limit differs between C++ and Rust");
static_assert(sizeof(InterfaceView::name) == sizeof(BrookRustRouteInterfaceRecord::name), "interface name width differs");
static_assert(sizeof(InterfaceView::mac) == sizeof(BrookRustRouteInterfaceRecord::hardware_address),
              "hardware address width differs");

// One InterfaceView as the export takes it: every field copied, the bool as a byte.
inline BrookRustRouteInterfaceRecord RouteInterfaceRecordOf(const InterfaceView& view) {
    BrookRustRouteInterfaceRecord record{};
    record.index = view.index;
    record.flags = view.flags;
    record.mtu = view.mtu;
    record.address = view.address;
    record.netmask = view.netmask;
    record.gateway = view.gateway;
    record.hardware_type = view.hardwareType;
    for (size_t i = 0; i < sizeof(view.mac); ++i) record.hardware_address[i] = view.mac[i];
    for (size_t i = 0; i < sizeof(view.name); ++i) record.name[i] = static_cast<uint8_t>(view.name[i]);
    record.operational_state = view.operState;
    record.dynamic = view.dynamic ? 1 : 0;
    return record;
}

inline BrookRustRouteMessageAddressing RouteMessageAddressingOf(uint16_t type, uint16_t flags, uint32_t sequence,
                                                                uint32_t port) {
    BrookRustRouteMessageAddressing addressing{};
    addressing.message_type = type;
    addressing.flags = flags;
    addressing.sequence = sequence;
    addressing.port = port;
    return addressing;
}

class RouteReply {
public:
    // The buffer is lent to Rust on each call with exactly this capacity. A limit of 0 means
    // RouteDatagramLimit (Rust applies it).
    RouteReply(void* p, uint32_t n, uint32_t limit = RouteDatagramLimit)
        : bytes_(static_cast<uint8_t*>(p)), capacity_(n), limit_(limit) {}

    uint32_t size() const { return brook_rust_networking_netlink_route_size(progress_); }
    bool ok() const { return brook_rust_networking_netlink_route_succeeded(progress_); }
    // Datagram framing of the built bytes: [offset(i), offset(i+1)) is one datagram for
    // i < datagramCount(). Every datagram holds whole messages.
    uint32_t datagramCount() const { return brook_rust_networking_netlink_route_datagram_count(progress_); }
    uint32_t datagramOffset(uint32_t i) const {
        return brook_rust_networking_netlink_route_datagram_offset(progress_, i);
    }
    static uint8_t prefixLength(uint32_t mask) { return brook_rust_networking_netlink_route_prefix_length(mask); }

    void link(uint16_t type, uint16_t flags, uint32_t sequence, uint32_t port, const InterfaceView& v,
              uint32_t change = 0) {
        progress_ = brook_rust_networking_netlink_route_link(progress_, output(), limit_,
                                                             RouteMessageAddressingOf(type, flags, sequence, port),
                                                             RouteInterfaceRecordOf(v), change);
    }
    void address(uint16_t type, uint16_t flags, uint32_t sequence, uint32_t port, const InterfaceView& v) {
        progress_ = brook_rust_networking_netlink_route_address(progress_, output(), limit_,
                                                                RouteMessageAddressingOf(type, flags, sequence, port),
                                                                RouteInterfaceRecordOf(v));
    }
    // Main-table routes (default, connected subnet) and/or local-table routes. type is
    // RTM_NEWROUTE or RTM_DELROUTE.
    void routes(uint16_t type, uint16_t flags, uint32_t sequence, uint32_t port, const InterfaceView& v,
                bool mainTable, bool localTable) {
        progress_ = brook_rust_networking_netlink_route_routes(progress_, output(), limit_,
                                                               RouteMessageAddressingOf(type, flags, sequence, port),
                                                               RouteInterfaceRecordOf(v), mainTable ? 1 : 0,
                                                               localTable ? 1 : 0);
    }
    // Complete framing must validate before any socket queue publication. More interfaces than
    // Rust takes are refused (D2): the reply fails and this returns ENOBUFS.
    int build(const void* input, uint32_t length, uint32_t port, const InterfaceView* interfaces, uint32_t count,
              bool privateSetup = false) {
        BrookRustRouteInterfaceList list{};
        list.count = count;
        for (uint32_t i = 0; i < count && i < BrookRustRouteReplyMaximumInterfaces; ++i)
            list.records[i] = RouteInterfaceRecordOf(interfaces[i]);
        const BrookRustForeignBytes requests{static_cast<const uint8_t*>(input), size_t{length}};
        const BrookRustRouteReplyBuildOutcome outcome = brook_rust_networking_netlink_route_build(
            progress_, output(), limit_, requests, port, list, privateSetup ? 1 : 0);
        progress_ = outcome.progress;
        return outcome.status;
    }

private:
    BrookRustForeignBytesMut output() const { return BrookRustForeignBytesMut{bytes_, size_t{capacity_}}; }

    uint8_t* bytes_;
    uint32_t capacity_;
    uint32_t limit_;
    BrookRustRouteReplyProgress progress_{};
};

}  // namespace brook::rust_facade
