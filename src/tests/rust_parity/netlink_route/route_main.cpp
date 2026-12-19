// Parity for RouteReply::build (netlink_route.h): the C++ original against the Rust port through its
// facade (src/kernel/src/rust_facade/NetlinkRoute.h), and the facade against the golden captured from
// C++. Every reply buffer is sentinel-filled with a guard byte on each side and recorded up to its
// last changed byte (NetlinkRouteCorpus.h), so a byte written past the reply, or left behind by a
// failed one, changes the record. Each request batch is its own allocation, one byte in, so it is
// unaligned. Compare mode adds random batches over random interface lists (0 to
// BrookRustRouteReplyMaximumInterfaces views, so the export's bound is reached) to the golden corpus.
//
// Declared deviations from the C++ original, applied to the C++ outcome in compare mode and to the
// golden record in replay (both callers publish only size() bytes, 0 for a failed reply):
//   D1  a failed reply leaves the buffer untouched. The original had written a prefix before it ran
//       out of room or datagrams.
// D2 of the facade (more interfaces than the bound, overlapping buffers) is unreachable here: the
// corpus never passes more than the bound and every buffer is its own allocation.
#include <cstdint>

#include "NetlinkNotifyCorpus.h"
#include "NetlinkRouteCorpus.h"
#include "Parity.h"
#include "netlink_route.h"
#include "rust_facade/NetlinkRoute.h"

using namespace brook::netlink_route_corpus;
using brook::InterfaceView;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// Seed for the random cases compare mode adds ("NLROUTE2").
constexpr uint64_t CompareSeed = 0x4e4c524f55544532ULL;

static_assert(BrookRustRouteReplyMaximumInterfaces >= InterfaceCount, "the golden's interfaces exceed the bound");

// D1 (top of the file).
BuildOutcome WithDeclaredDeviations(BuildOutcome original) {
    if (!original.reply.ok) original.reply.written.clear();
    return original;
}

void Check(brook::parity::ParityRun& run, const BuildCase& c, const InterfaceView* interfaces, uint32_t count) {
    const BuildOutcome cpp = RunBuild<brook::RouteReply>(c, interfaces, count);
    const BuildOutcome rust = RunBuild<brook::rust_facade::RouteReply>(c, interfaces, count);
    if (!cpp.reply.guardsIntact || !rust.reply.guardsIntact) brook::parity::Fail("a reply wrote outside its buffer");
    Record inputs;
    inputs.U32(count).U32(c.capacity).U32(c.limit).Bool(c.setup);
    for (uint8_t byte : c.input) inputs.U8(byte);
    CHECK_PARITY(run, inputs, EncodeBuild(c, WithDeclaredDeviations(cpp)), EncodeBuild(c, rust));
}

void Compare(brook::parity::ParityRun& run) {
    ForEachFixedCase([&](const BuildCase& c) { Check(run, c, Interfaces, InterfaceCount); });
    SplitMix64 golden(CorpusSeed);
    for (uint32_t i = 0; i < RandomCases; ++i) Check(run, RandomCase(golden, i), Interfaces, InterfaceCount);
    SplitMix64 random(CompareSeed);
    const uint64_t count = brook::parity::CaseCount();
    InterfaceView views[BrookRustRouteReplyMaximumInterfaces];
    for (uint64_t i = 0; i < count; ++i) {
        const uint32_t viewCount = static_cast<uint32_t>(random.NextBelow(BrookRustRouteReplyMaximumInterfaces + 1));
        for (uint32_t v = 0; v < viewCount; ++v) views[v] = brook::netlink_notify_corpus::RandomView(random);
        Check(run, RandomCase(random, static_cast<uint32_t>(i)), views, viewCount);
    }
}

struct DecodedRecord {
    BuildCase c;
    BuildOutcome outcome;
};

// EncodeBuild's inverse (NetlinkRouteCorpus.h), for golden replay.
DecodedRecord Decode(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    DecodedRecord decoded;
    const uint32_t inputBytes = reader.U32();
    for (uint32_t i = 0; i < inputBytes; ++i) decoded.c.input.push_back(reader.U8());
    decoded.c.capacity = reader.U32();
    decoded.c.limit = reader.U32();
    decoded.c.setup = reader.Bool();
    decoded.outcome.result = reader.I64();
    ReplyOutcome& reply = decoded.outcome.reply;
    reply.ok = reader.Bool();
    reply.size = reader.U32();
    reply.datagrams = reader.U32();
    for (uint32_t i = 0; i <= reply.datagrams + 1; ++i) reply.offsets.push_back(reader.U32());
    const uint32_t written = reader.U32();
    for (uint32_t i = 0; i < written; ++i) reply.written.push_back(reader.U8());
    if (reader.Remaining() != 0) brook::parity::Fail("golden record longer than its decoder expects");
    return decoded;
}

Record Replay(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    return EncodeBuild(decoded.c, RunBuild<brook::rust_facade::RouteReply>(decoded.c));
}

// The golden record with D1 applied. The decoder must reproduce the record exactly first, so a
// decoding mistake cannot hide behind the deviation.
Record GoldenWithDeclaredDeviations(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    if (EncodeBuild(decoded.c, decoded.outcome).Bytes() != goldenRecord) {
        brook::parity::Fail("golden record does not survive Decode then Encode");
    }
    return EncodeBuild(decoded.c, WithDeclaredDeviations(decoded.outcome));
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"netlink_route", Compare, Replay}, GoldenWithDeclaredDeviations);
}
