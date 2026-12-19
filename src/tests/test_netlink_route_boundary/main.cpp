// The NETLINK_ROUTE reply exports' refusals (task #50), called directly through the generated header
// and through the facade: a buffer the boundary refuses, a request batch overlapping the reply, more
// interfaces than BrookRustRouteReplyMaximumInterfaces, and reply progress the exports could not have
// produced each fail the reply, report nothing to publish and leave every byte of the lent buffer
// untouched. A reply that runs out of room leaves it untouched too (deviation D1). Valid inputs are
// covered by parity_netlink_route and parity_netlink_notify.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "brook_rust.h"
#include "netlink_route.h"
#include "rust_facade/NetlinkRoute.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint8_t Sentinel = 0xa5;
constexpr uint32_t ReplyBytes = 4096;
// Bytes after the reply that must stay untouched as well.
constexpr uint32_t GuardBytes = 16;
constexpr uint32_t Port = 99;

using brook::InterfaceView;

InterfaceView Ethernet() {
    InterfaceView view{};
    view.index = 2;
    view.flags = 0x10003;
    view.mtu = 1500;
    view.address = 0x0f02000a;
    view.netmask = 0x00ffffff;
    view.gateway = 0x0202000a;
    view.hardwareType = 1;
    std::memcpy(view.name, "eth0", 5);
    return view;
}

std::vector<uint8_t> LinkDumpRequest() {
    const brook::RouteMessage header{sizeof(brook::RouteMessage) + 1, brook::RouteGetLink, 0x301, 7, 777};
    std::vector<uint8_t> request(header.length, 0);
    std::memcpy(request.data(), &header, sizeof(header));
    return request;
}

BrookRustRouteReplyProgress Fresh() { return BrookRustRouteReplyProgress{}; }

BrookRustRouteInterfaceList OneInterface() {
    BrookRustRouteInterfaceList list{};
    list.records[0] = brook::rust_facade::RouteInterfaceRecordOf(Ethernet());
    list.count = 1;
    return list;
}

void ExpectUntouched(const std::vector<uint8_t>& buffer) {
    for (uint8_t byte : buffer) CHECK(byte == Sentinel);
}

void ExpectFailed(const BrookRustRouteReplyProgress& progress) {
    CHECK(progress.failed != 0);
    CHECK(!brook_rust_networking_netlink_route_succeeded(progress));
    CHECK(brook_rust_networking_netlink_route_size(progress) == 0);
    CHECK(brook_rust_networking_netlink_route_datagram_count(progress) == 0);
}

BrookRustForeignBytesMut Output(std::vector<uint8_t>& buffer) {
    return BrookRustForeignBytesMut{buffer.data(), size_t{ReplyBytes}};
}

void BuildRefusals() {
    const std::vector<uint8_t> request = LinkDumpRequest();
    const BrookRustForeignBytes requests{request.data(), request.size()};
    {
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        const BrookRustForeignBytesMut nullWithLength{nullptr, size_t{ReplyBytes}};
        const auto outcome = brook_rust_networking_netlink_route_build(Fresh(), nullWithLength, 0, requests, Port,
                                                                       OneInterface(), 0);
        ExpectFailed(outcome.progress);
        CHECK(outcome.status == -105);
    }
    {
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        const BrookRustForeignBytes nullRequests{nullptr, request.size()};
        const auto outcome =
            brook_rust_networking_netlink_route_build(Fresh(), Output(buffer), 0, nullRequests, Port, OneInterface(), 0);
        ExpectFailed(outcome.progress);
        ExpectUntouched(buffer);
    }
    {
        // The request batch inside the reply buffer.
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        const BrookRustForeignBytes inside{buffer.data() + 100, request.size()};
        const auto outcome =
            brook_rust_networking_netlink_route_build(Fresh(), Output(buffer), 0, inside, Port, OneInterface(), 0);
        ExpectFailed(outcome.progress);
        ExpectUntouched(buffer);
    }
    {
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        BrookRustRouteInterfaceList tooMany = OneInterface();
        tooMany.count = BrookRustRouteReplyMaximumInterfaces + 1;
        const auto outcome =
            brook_rust_networking_netlink_route_build(Fresh(), Output(buffer), 0, requests, Port, tooMany, 0);
        ExpectFailed(outcome.progress);
        ExpectUntouched(buffer);
    }
    {
        // Progress past the capacity, and datagram starts out of order.
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        BrookRustRouteReplyProgress pastCapacity = Fresh();
        pastCapacity.used = ReplyBytes + 1;
        pastCapacity.open_datagram_start = ReplyBytes + 1;
        ExpectFailed(brook_rust_networking_netlink_route_build(pastCapacity, Output(buffer), 0, requests, Port,
                                                               OneInterface(), 0).progress);
        BrookRustRouteReplyProgress disordered = Fresh();
        disordered.used = 100;
        disordered.open_datagram_start = 50;
        disordered.completed_datagrams = 2;
        disordered.completed_starts[0] = 40;
        disordered.completed_starts[1] = 20;
        ExpectFailed(brook_rust_networking_netlink_route_build(disordered, Output(buffer), 0, requests, Port,
                                                               OneInterface(), 0).progress);
        BrookRustRouteReplyProgress tooManyDatagrams = Fresh();
        tooManyDatagrams.completed_datagrams = BrookRustRouteMaximumDatagrams + 1;
        ExpectFailed(brook_rust_networking_netlink_route_build(tooManyDatagrams, Output(buffer), 0, requests, Port,
                                                               OneInterface(), 0).progress);
        ExpectUntouched(buffer);
    }
    {
        // Out of room: the reply fails and the buffer stays untouched (D1).
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        const BrookRustForeignBytesMut small{buffer.data(), size_t{40}};
        const auto outcome =
            brook_rust_networking_netlink_route_build(Fresh(), small, 0, requests, Port, OneInterface(), 0);
        ExpectFailed(outcome.progress);
        CHECK(outcome.status == -105);
        ExpectUntouched(buffer);
    }
}

void NotificationRefusals() {
    const BrookRustRouteInterfaceRecord record = brook::rust_facade::RouteInterfaceRecordOf(Ethernet());
    const BrookRustRouteMessageAddressing addressing = brook::rust_facade::RouteMessageAddressingOf(24, 0, 0, 0);
    const BrookRustForeignBytesMut nullWithLength{nullptr, size_t{ReplyBytes}};
    ExpectFailed(brook_rust_networking_netlink_route_link(Fresh(), nullWithLength, 0, addressing, record, 0));
    ExpectFailed(brook_rust_networking_netlink_route_address(Fresh(), nullWithLength, 0, addressing, record));
    ExpectFailed(brook_rust_networking_netlink_route_routes(Fresh(), nullWithLength, 0, addressing, record, 1, 1));
    std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
    BrookRustRouteReplyProgress pastCapacity = Fresh();
    pastCapacity.used = ReplyBytes + 1;
    ExpectFailed(brook_rust_networking_netlink_route_link(pastCapacity, Output(buffer), 0, addressing, record, 0));
    ExpectFailed(brook_rust_networking_netlink_route_address(pastCapacity, Output(buffer), 0, addressing, record));
    ExpectFailed(brook_rust_networking_netlink_route_routes(pastCapacity, Output(buffer), 0, addressing, record, 1, 1));
    // Out of room.
    const BrookRustForeignBytesMut small{buffer.data(), size_t{30}};
    ExpectFailed(brook_rust_networking_netlink_route_link(Fresh(), small, 0, addressing, record, 0));
    ExpectFailed(brook_rust_networking_netlink_route_address(Fresh(), small, 0, addressing, record));
    ExpectFailed(brook_rust_networking_netlink_route_routes(Fresh(), small, 0, addressing, record, 1, 1));
    ExpectUntouched(buffer);
}

// The refusals the facade can still produce: too many interfaces, and a request batch inside the
// reply buffer. Each must fail the reply (ENOBUFS, ok() false, nothing to publish) and write nothing.
// The facade's other refusals cannot be reached through it: it lends its own buffer at its own
// capacity and hands back only progress Rust returned.
void FacadeRefusals() {
    const std::vector<uint8_t> request = LinkDumpRequest();
    std::vector<InterfaceView> views(BrookRustRouteReplyMaximumInterfaces + 1, Ethernet());
    {
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        brook::rust_facade::RouteReply reply(buffer.data(), ReplyBytes);
        CHECK(reply.build(request.data(), static_cast<uint32_t>(request.size()), Port, views.data(),
                          static_cast<uint32_t>(views.size())) == -105);
        CHECK(!reply.ok() && reply.size() == 0 && reply.datagramCount() == 0);
        ExpectUntouched(buffer);
        // The bound itself is accepted.
        brook::rust_facade::RouteReply full(buffer.data(), ReplyBytes);
        CHECK(full.build(request.data(), static_cast<uint32_t>(request.size()), Port, views.data(),
                         BrookRustRouteReplyMaximumInterfaces) == 0);
        CHECK(full.ok() && full.datagramCount() == 1);
    }
    {
        std::vector<uint8_t> buffer(ReplyBytes + GuardBytes, Sentinel);
        std::memcpy(buffer.data() + 200, request.data(), request.size());
        const std::vector<uint8_t> before = buffer;
        brook::rust_facade::RouteReply reply(buffer.data(), ReplyBytes);
        CHECK(reply.build(buffer.data() + 200, static_cast<uint32_t>(request.size()), Port, views.data(), 1) == -105);
        CHECK(!reply.ok() && reply.size() == 0);
        CHECK(buffer == before);
        // A failed reply stays failed: later calls publish nothing and write nothing.
        reply.link(brook::RouteNewLink, 0, 0, 0, views[0]);
        CHECK(!reply.ok() && reply.datagramCount() == 0);
        CHECK(buffer == before);
    }
}

}  // namespace

int main() {
    BuildRefusals();
    NotificationRefusals();
    FacadeRefusals();
    std::puts("test_netlink_route_boundary: OK");
    return 0;
}
