// golden-source: src/kernel/src/netlink_route.h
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
constexpr uint64_t CorpusSeed = 0x4e45544c494e4b52ULL;
constexpr uint32_t RandomCases = 20000;
constexpr uint32_t BufferBytes = 4096;
constexpr uint8_t Fill = 0xa5;
constexpr uint32_t Port = 12345;
const InterfaceView Interfaces[] = {
    {1, 0x49, 65536, 0x0100007f, 0xff, 772, {}, "lo"},
    {2, 0x10003, 1500, 0x0f02000a, 0x00ffffff, 1, {1,2,3,4,5,6}, "eth0", 0x0202000a, 6, true},
    {3, 1, 1400, 0, 0, 1, {}, "long-interfacex"},
};

using Bytes = std::vector<uint8_t>;
Bytes Message(uint16_t type, uint16_t flags, uint32_t sequence, const Bytes& payload)
{
    RouteMessage header{static_cast<uint32_t>(sizeof(RouteMessage) + payload.size()), type, flags,
                        sequence, 777};
    Bytes data(header.length);
    std::memcpy(data.data(), &header, sizeof(header));
    if (!payload.empty()) std::memcpy(data.data() + sizeof(header), payload.data(), payload.size());
    return data;
}

void AppendAligned(Bytes& packet, const Bytes& message)
{
    while (packet.size() % 4) packet.push_back(0xee);
    packet.insert(packet.end(), message.begin(), message.end());
}

void Capture(GoldenWriter& out, const Bytes& input, uint32_t capacity, uint32_t limit, bool setup)
{
    std::array<uint8_t, BufferBytes + 2> output;
    output.fill(Fill);
    assert(capacity <= BufferBytes);
    Bytes unaligned(1, Fill);
    unaligned.insert(unaligned.end(), input.begin(), input.end());
    RouteReply reply(output.data() + 1, capacity, limit);
    const int result = reply.build(unaligned.data() + 1, input.size(), Port, Interfaces,
                                   sizeof(Interfaces) / sizeof(Interfaces[0]), setup);
    assert(output.front() == Fill &&
           std::all_of(output.begin() + 1 + capacity, output.end(), [](uint8_t byte) { return byte == Fill; }));
    // Include all altered output, including incomplete bytes after an error.
    // The omitted suffix contains only the known initial value.
    uint32_t span = capacity;
    while (span && output[span] == Fill) --span;
    Record record;
    record.U32(input.size());
    for (uint8_t byte : input) record.U8(byte);
    record.U32(capacity).U32(limit).Bool(setup).I64(result).Bool(reply.ok())
          .U32(reply.size()).U32(reply.datagramCount());
    for (uint32_t i = 0; i <= reply.datagramCount() + 1; ++i) record.U32(reply.datagramOffset(i));
    record.U32(span);
    for (uint32_t i = 1; i <= span; ++i) record.U8(output[i]);
    out.Add(record);
}

void FixedCases(GoldenWriter& out)
{
    for (uint16_t type : {RouteGetLink, RouteGetAddress, RouteGetRoute,
                          RouteNewLink, RouteNewAddress, RouteNewRoute}) {
        for (uint8_t family : std::array<uint8_t, 5>{0, 2, 10, 17, 99}) {
            for (uint16_t flags : std::array<uint16_t, 4>{0, 1, 0x101, 0x301}) {
                const auto request = Message(type, flags, 5, {family});
                Capture(out, request, BufferBytes, 0, false);
                Capture(out, request, 400, 128, true);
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
                Capture(out, request, capacity, 0, false);
        }
    }
    linkPayload[4] = linkPayload[8] = linkPayload[12] = 1;
    const auto link = Message(RouteNewLink, 5, 42, linkPayload);
    const auto address = Message(RouteNewAddress, 0x605, 43,
        {2,8,128,254,1,0,0,0, 8,0,1,0,127,0,0,1, 8,0,2,0,127,0,0,1});
    auto pair = link;
    AppendAligned(pair, address);
    Capture(out, pair, BufferBytes, 48, false);
    Capture(out, pair, BufferBytes, 48, true);

    Bytes chain;
    for (uint32_t i = 0; i < 36; ++i) AppendAligned(chain, Message(70, 1, i, {2}));
    for (uint32_t cut : {0u, 16u, 17u, 18u, 19u, 20u, 21u, 35u, 36u, 37u})
        Capture(out, Bytes(chain.begin(), chain.begin() + cut), BufferBytes, 40, false);
    Capture(out, chain, BufferBytes, 40, false);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    FixedCases(out);
    SplitMix64 random(CorpusSeed);
    constexpr uint16_t Types[] = {RouteGetLink, RouteGetAddress, RouteGetRoute,
                                  RouteNewLink, RouteNewAddress, RouteNewRoute, 70};
    constexpr uint16_t Flags[] = {0, 1, 5, 0x301, 0x605, 0xffff};
    constexpr uint8_t Families[] = {0, 2, 10, 17, 99};
    for (uint32_t i = 0; i < RandomCases; ++i) {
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
        Capture(out, request, capacity, limit, i % 2 != 0);
    }
    out.WriteTo(argv[2]);
}
