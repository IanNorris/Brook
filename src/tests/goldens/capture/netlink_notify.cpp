// golden-source: src/kernel/src/netlink_route.h
// Multicast notification encoders (syscall_socket.cpp calls them directly): link() with a change
// mask, address() and routes() with the Del types, and routes() with both tables. They live in their
// own golden because netlink_route.bin is already over the 2 MB cap and its records must not change.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

#include "GoldenWriter.h"
#include "netlink_route.h"

using namespace brook;
using namespace brook::golden;

namespace {
constexpr uint64_t CorpusSeed = 0x4e4f54494659ULL;
constexpr uint32_t RandomCases = 1500;
constexpr uint32_t BufferBytes = 4096;
constexpr uint8_t Fill = 0x5a;
// Notifications are published with port 0 and sequence 0 by syscall_socket.cpp.
constexpr uint32_t NotifyPort = 0;
constexpr uint32_t NotifySequence = 0;

enum Operation : uint8_t { LinkOperation, AddressOperation, RoutesOperation };

struct Call {
    Operation op;
    uint16_t type;
    uint16_t flags;
    uint32_t change;
    uint32_t capacity;
    uint32_t limit;
    bool mainTable;
    bool localTable;
};

InterfaceView Base(uint32_t index, uint32_t flags, uint16_t hardwareType, const char* name)
{
    InterfaceView view{};
    view.index = index;
    view.flags = flags;
    view.mtu = hardwareType == 772 ? 65536 : 1500;
    view.hardwareType = hardwareType;
    // The kernel name is at most 15 characters, so the 16th byte stays the terminating nul.
    for (uint32_t i = 0; name[i] && i < sizeof(view.name) - 1; ++i) view.name[i] = name[i];
    return view;
}

// Interfaces that match what the kernel publishes: loopback, a DHCP ethernet link with a gateway,
// a static ethernet link with no broadcast flag, and a down link with no address.
const InterfaceView Interfaces[] = {
    [] {
        auto view = Base(1, 0x49, 772, "lo");
        view.address = 0x0100007f;
        view.netmask = 0xff;
        view.operState = 6;
        return view;
    }(),
    [] {
        auto view = Base(2, 0x10003, 1, "eth0");
        view.address = 0x0f02000a;
        view.netmask = 0x00ffffff;
        view.gateway = 0x0202000a;
        view.mac[0] = 0x02;
        view.mac[5] = 0x33;
        view.operState = 6;
        view.dynamic = true;
        return view;
    }(),
    [] {
        auto view = Base(3, 0x1003, 1, "wlan0");
        view.address = 0x0a00a8c0;
        view.netmask = 0x00ffffff;
        view.gateway = 0x0100a8c0;
        view.operState = 2;
        return view;
    }(),
    [] {
        auto view = Base(4, 0x10001, 1, "long-interfacex");
        view.address = 0x0101010a;
        view.netmask = 0x0000ffff;
        view.operState = 0;
        return view;
    }(),
};

void Capture(GoldenWriter& out, const Call& call, const InterfaceView& view)
{
    std::array<uint8_t, BufferBytes + 2> output;
    output.fill(Fill);
    assert(call.capacity <= BufferBytes);
    RouteReply reply(output.data() + 1, call.capacity, call.limit);
    switch (call.op) {
    case LinkOperation:
        reply.link(call.type, call.flags, NotifySequence, NotifyPort, view, call.change);
        break;
    case AddressOperation:
        reply.address(call.type, call.flags, NotifySequence, NotifyPort, view);
        break;
    case RoutesOperation:
        reply.routes(call.type, call.flags, NotifySequence, NotifyPort, view, call.mainTable, call.localTable);
        break;
    }
    assert(output.front() == Fill &&
           std::all_of(output.begin() + 1 + call.capacity, output.end(), [](uint8_t byte) { return byte == Fill; }));
    // Include all altered output, including incomplete bytes after an error.
    // The omitted suffix contains only the known initial value.
    uint32_t span = call.capacity;
    while (span && output[span] == Fill) --span;
    Record record;
    record.U32(call.op).U32(call.type).U32(call.flags).U32(call.change).U32(call.capacity).U32(call.limit)
          .Bool(call.mainTable).Bool(call.localTable);
    record.U32(view.index).U32(view.flags).U32(view.mtu).U32(view.address).U32(view.netmask)
          .U32(view.hardwareType);
    for (uint8_t byte : view.mac) record.U8(byte);
    for (char c : view.name) record.U8(static_cast<uint8_t>(c));
    record.U32(view.gateway).U8(view.operState).Bool(view.dynamic);
    record.Bool(reply.ok()).U32(reply.size()).U32(reply.datagramCount());
    for (uint32_t i = 0; i <= reply.datagramCount() + 1; ++i) record.U32(reply.datagramOffset(i));
    record.U32(span);
    for (uint32_t i = 1; i <= span; ++i) record.U8(output[i]);
    out.Add(record);
}

void FixedCases(GoldenWriter& out)
{
    constexpr uint16_t LinkTypes[] = {RouteNewLink, RouteDelLink};
    constexpr uint16_t AddressTypes[] = {RouteNewAddress, RouteDelAddress};
    constexpr uint16_t RouteTypes[] = {RouteNewRoute, RouteDelRoute};
    constexpr uint32_t Changes[] = {0, 1, 0x80000000u, ~0u};
    constexpr uint32_t Capacities[] = {0, 15, 16, 40, 100, 300, BufferBytes};
    constexpr uint16_t Flags[] = {0, 2};
    for (const auto& view : Interfaces) {
        for (uint16_t type : LinkTypes)
            for (uint32_t change : Changes)
                for (uint16_t flags : Flags)
                    for (uint32_t capacity : Capacities)
                        Capture(out, {LinkOperation, type, flags, change, capacity, 0, false, false}, view);
        for (uint16_t type : AddressTypes)
            for (uint16_t flags : Flags)
                for (uint32_t capacity : Capacities)
                    Capture(out, {AddressOperation, type, flags, 0, capacity, 0, false, false}, view);
        for (uint16_t type : RouteTypes)
            for (bool mainTable : {false, true})
                for (bool localTable : {false, true})
                    for (uint32_t capacity : Capacities)
                        Capture(out, {RoutesOperation, type, 0, 0, capacity, 0, mainTable, localTable}, view);
    }
    // Multicast-sized datagram splits: every routes() message becomes its own datagram at limit 1.
    for (uint32_t limit : {1u, 40u, 200u})
        for (const auto& view : Interfaces)
            Capture(out, {RoutesOperation, RouteNewRoute, 0, 0, BufferBytes, limit, true, true}, view);
}

InterfaceView RandomView(SplitMix64& random)
{
    constexpr uint32_t Flags[] = {0x10003, 0x1003, 0x10001, 0x49, 0x1, 0x0};
    constexpr uint32_t Netmasks[] = {0x00ffffff, 0xffffffff, 0x0, 0x0000ffff, 0xff};
    constexpr uint32_t Addresses[] = {0x0f02000a, 0x0100007f, 0, 0x0101010a};
    constexpr uint8_t OperStates[] = {0, 2, 6, 1};
    InterfaceView view{};
    view.index = static_cast<uint32_t>(random.NextBelow(8));
    view.flags = Flags[random.NextBelow(sizeof(Flags) / sizeof(Flags[0]))];
    view.hardwareType = random.NextBelow(2) ? 772 : 1;
    view.mtu = random.NextBelow(65536);
    view.address = Addresses[random.NextBelow(sizeof(Addresses) / sizeof(Addresses[0]))];
    view.netmask = Netmasks[random.NextBelow(sizeof(Netmasks) / sizeof(Netmasks[0]))];
    view.gateway = random.NextBelow(2) ? static_cast<uint32_t>(random.NextU32()) : 0;
    for (auto& byte : view.mac) byte = static_cast<uint8_t>(random.NextU32());
    const uint32_t length = random.NextBelow(sizeof(view.name));
    for (uint32_t i = 0; i < length; ++i) view.name[i] = static_cast<char>('a' + random.NextBelow(26));
    view.operState = random.NextBelow(4) ? OperStates[random.NextBelow(sizeof(OperStates))]
                                         : static_cast<uint8_t>(random.NextU32());
    view.dynamic = random.NextBelow(2) != 0;
    return view;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    FixedCases(out);
    SplitMix64 random(CorpusSeed);
    constexpr uint16_t Types[] = {RouteNewLink, RouteDelLink, RouteNewAddress, RouteDelAddress,
                                  RouteNewRoute, RouteDelRoute};
    constexpr uint16_t Flags[] = {0, 2, 0x300, 0xffff};
    for (uint32_t i = 0; i < RandomCases; ++i) {
        Call call{};
        call.op = static_cast<Operation>(random.NextBelow(3));
        call.type = Types[random.NextBelow(sizeof(Types) / sizeof(Types[0]))];
        call.flags = Flags[random.NextBelow(sizeof(Flags) / sizeof(Flags[0]))];
        call.change = random.NextU32();
        call.capacity = random.NextBelow(BufferBytes + 1);
        call.limit = random.NextBelow(450);
        call.mainTable = random.NextBelow(2) != 0;
        call.localTable = random.NextBelow(2) != 0;
        Capture(out, call, RandomView(random));
    }
    out.WriteTo(argv[2]);
}
