#pragma once
// Inputs and record layout of the netlink_route golden (RouteReply::build), shared by the capture
// program (src/tests/goldens/capture/netlink_route.cpp) and parity_netlink_route. Every case runs
// against a reply class given as a template parameter: brook::RouteReply when capturing, and both
// it and brook::rust_facade::RouteReply in parity. The record holds every reply byte that changed
// (the buffer is sentinel-filled first), so a byte written past the reply, or left behind by a
// failed one, changes it.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "GoldenWriter.h"
#include "netlink_route.h"

namespace brook::netlink_route_corpus {

using golden::Record;
using golden::SplitMix64;
using Bytes = std::vector<uint8_t>;

constexpr uint64_t CorpusSeed = 0x4e45544c494e4b52ULL;
constexpr uint32_t RandomCases = 20000;
constexpr uint32_t BufferBytes = 4096;
constexpr uint8_t Fill = 0xa5;
constexpr uint32_t Port = 12345;
inline const InterfaceView Interfaces[] = {
    {1, 0x49, 65536, 0x0100007f, 0xff, 772, {}, "lo"},
    {2, 0x10003, 1500, 0x0f02000a, 0x00ffffff, 1, {1,2,3,4,5,6}, "eth0", 0x0202000a, 6, true},
    {3, 1, 1400, 0, 0, 1, {}, "long-interfacex"},
};
constexpr uint32_t InterfaceCount = sizeof(Interfaces) / sizeof(Interfaces[0]);

struct BuildCase {
    Bytes input;
    uint32_t capacity = 0;
    uint32_t limit = 0;
    bool setup = false;
};

// What a reply reports after an operation, and the bytes it changed (`written`: the buffer up to
// its last byte that is no longer Fill, empty when none changed).
struct ReplyOutcome {
    bool ok = false;
    uint32_t size = 0;
    uint32_t datagrams = 0;
    // datagramOffset(i) for i = 0 .. datagrams + 1.
    std::vector<uint32_t> offsets;
    Bytes written;
    // The bytes before and after the lent capacity were never touched.
    bool guardsIntact = true;
};

struct BuildOutcome {
    int64_t result = 0;
    ReplyOutcome reply;
};

inline Bytes Message(uint16_t type, uint16_t flags, uint32_t sequence, const Bytes& payload)
{
    RouteMessage header{static_cast<uint32_t>(sizeof(RouteMessage) + payload.size()), type, flags,
                        sequence, 777};
    Bytes data(header.length);
    std::memcpy(data.data(), &header, sizeof(header));
    if (!payload.empty()) std::memcpy(data.data() + sizeof(header), payload.data(), payload.size());
    return data;
}

inline void AppendAligned(Bytes& packet, const Bytes& message)
{
    while (packet.size() % 4) packet.push_back(0xee);
    packet.insert(packet.end(), message.begin(), message.end());
}

// Runs `operate(reply)` on a reply of `capacity` bytes over a Fill buffer with one guard byte on
// each side, and reads back what it reports.
template <class Reply, class Operate>
ReplyOutcome RunReply(uint32_t capacity, uint32_t limit, uint8_t fill, Operate&& operate)
{
    std::array<uint8_t, BufferBytes + 2> output;
    output.fill(fill);
    ReplyOutcome outcome;
    if (capacity > BufferBytes) {
        outcome.guardsIntact = false;
        return outcome;
    }
    Reply reply(output.data() + 1, capacity, limit);
    operate(reply);
    outcome.guardsIntact = output.front() == fill &&
        std::all_of(output.begin() + 1 + capacity, output.end(), [&](uint8_t byte) { return byte == fill; });
    outcome.ok = reply.ok();
    outcome.size = reply.size();
    outcome.datagrams = reply.datagramCount();
    for (uint32_t i = 0; i <= outcome.datagrams + 1; ++i) outcome.offsets.push_back(reply.datagramOffset(i));
    // Include all altered output, including incomplete bytes after an error.
    // The omitted suffix contains only the known initial value.
    uint32_t span = capacity;
    while (span && output[span] == fill) --span;
    outcome.written.assign(output.begin() + 1, output.begin() + 1 + span);
    return outcome;
}

inline void EncodeReply(Record& record, const ReplyOutcome& reply)
{
    record.Bool(reply.ok).U32(reply.size).U32(reply.datagrams);
    for (uint32_t offset : reply.offsets) record.U32(offset);
    record.U32(static_cast<uint32_t>(reply.written.size()));
    for (uint8_t byte : reply.written) record.U8(byte);
}

template <class Reply>
BuildOutcome RunBuild(const BuildCase& c, const InterfaceView* interfaces = Interfaces,
                      uint32_t count = InterfaceCount)
{
    BuildOutcome outcome;
    // The request starts one byte into its allocation, so it is unaligned.
    Bytes unaligned(1, Fill);
    unaligned.insert(unaligned.end(), c.input.begin(), c.input.end());
    outcome.reply = RunReply<Reply>(c.capacity, c.limit, Fill, [&](Reply& reply) {
        outcome.result = reply.build(unaligned.data() + 1, static_cast<uint32_t>(c.input.size()), Port, interfaces,
                                     count, c.setup);
    });
    return outcome;
}

inline Record EncodeBuild(const BuildCase& c, const BuildOutcome& outcome)
{
    Record record;
    record.U32(static_cast<uint32_t>(c.input.size()));
    for (uint8_t byte : c.input) record.U8(byte);
    record.U32(c.capacity).U32(c.limit).Bool(c.setup).I64(outcome.result);
    EncodeReply(record, outcome.reply);
    return record;
}

template <class Visit>
void ForEachFixedCase(Visit&& visit)
{
    for (uint16_t type : {RouteGetLink, RouteGetAddress, RouteGetRoute,
                          RouteNewLink, RouteNewAddress, RouteNewRoute}) {
        for (uint8_t family : std::array<uint8_t, 5>{0, 2, 10, 17, 99}) {
            for (uint16_t flags : std::array<uint16_t, 4>{0, 1, 0x101, 0x301}) {
                const auto request = Message(type, flags, 5, {family});
                visit(BuildCase{request, BufferBytes, 0, false});
                visit(BuildCase{request, 400, 128, true});
            }
        }
    }
    Bytes linkPayload(16, 0);
    const auto badName = Bytes{3,0,3,0};
    const auto name = Bytes{7,0,3,0x80,'l','o',0,0};
    const auto other = Bytes{9,0,3,0,'e','t','h','0',0,0,0,0};
    for (uint8_t index : std::array<uint8_t, 3>{0, 2, 77}) {
        linkPayload[4] = index;
        for (const auto& attr : {Bytes{}, name, other, badName}) {
            auto payload = linkPayload;
            payload.insert(payload.end(), attr.begin(), attr.end());
            const auto request = Message(RouteGetLink, 1, 22, payload);
            for (uint32_t capacity : {0u, 15u, 16u, 35u, 36u, 143u, 144u, BufferBytes})
                visit(BuildCase{request, capacity, 0, false});
        }
    }
    linkPayload[4] = linkPayload[8] = linkPayload[12] = 1;
    const auto link = Message(RouteNewLink, 5, 42, linkPayload);
    const auto address = Message(RouteNewAddress, 0x605, 43,
        {2,8,128,254,1,0,0,0, 8,0,1,0,127,0,0,1, 8,0,2,0,127,0,0,1});
    auto pair = link;
    AppendAligned(pair, address);
    visit(BuildCase{pair, BufferBytes, 48, false});
    visit(BuildCase{pair, BufferBytes, 48, true});

    Bytes chain;
    for (uint32_t i = 0; i < 36; ++i) AppendAligned(chain, Message(70, 1, i, {2}));
    for (uint32_t cut : {0u, 16u, 17u, 18u, 19u, 20u, 21u, 35u, 36u, 37u})
        visit(BuildCase{Bytes(chain.begin(), chain.begin() + cut), BufferBytes, 40, false});
    visit(BuildCase{chain, BufferBytes, 40, false});

    // Keep the buffer length fixed while changing only nlmsghdr.length. A short-but-framed
    // request can produce a reply before its trailing bytes fail to frame as another message.
    const auto complete = Message(RouteGetLink, 0x301, 44, Bytes(8, 0));
    constexpr uint32_t HeaderBytes = sizeof(RouteMessage);
    for (uint32_t length : {0u, HeaderBytes - 1, HeaderBytes + 1,
                            static_cast<uint32_t>(complete.size()) + 1}) {
        auto request = complete;
        std::memcpy(request.data(), &length, sizeof(length));
        visit(BuildCase{request, BufferBytes, 0, false});
    }
}

// Case `i` of the random corpus, drawn from `random` (the golden draws RandomCases of them from
// CorpusSeed, in order).
inline BuildCase RandomCase(SplitMix64& random, uint32_t i)
{
    constexpr uint16_t Types[] = {RouteGetLink, RouteGetAddress, RouteGetRoute,
                                  RouteNewLink, RouteNewAddress, RouteNewRoute, 70};
    constexpr uint16_t Flags[] = {0, 1, 5, 0x301, 0x605, 0xffff};
    constexpr uint8_t Families[] = {0, 2, 10, 17, 99};
    const uint16_t type = Types[random.NextBelow(sizeof(Types) / sizeof(Types[0]))];
    const uint16_t flags = Flags[random.NextBelow(sizeof(Flags) / sizeof(Flags[0]))];
    const uint32_t capacity = random.NextBelow(750);
    const uint32_t limit = random.NextBelow(450);
    const auto family = Families[random.NextBelow(sizeof(Families))];
    const uint32_t n = random.NextBelow(49);
    Bytes payload(n);
    for (auto& byte : payload) byte = static_cast<uint8_t>(random.NextU32());
    if (n) payload[0] = family;
    auto request = Message(type, flags, i, payload);
    if (i % 13 == 0) AppendAligned(request, Message(RouteGetLink, 0x301, i+1, {2}));
    if (i % 17 == 0) request.resize(random.NextBelow(request.size()));
    return BuildCase{request, capacity, limit, i % 2 != 0};
}

}  // namespace brook::netlink_route_corpus
