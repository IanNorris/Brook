// Parity for the notification encoders of netlink_route.h (RouteReply::link, address, routes): the
// C++ original against the Rust port through its facade (src/kernel/src/rust_facade/NetlinkRoute.h),
// and the facade against the golden captured from C++ (NetlinkNotifyCorpus.h). Compare mode adds
// random calls, and random sequences of two to four calls on one reply, which exercise the reply
// state the facade hands back to Rust between calls; each step of a sequence is compared.
//
// Declared deviations from the C++ original, applied to the C++ outcome in compare mode and to the
// golden record in replay (syscall_socket.cpp publishes only datagramCount() datagrams, 0 for a
// failed reply):
//   D1  a failed call leaves the buffer as the reply's last successful call left it. The original
//       had written a prefix of the failing message first.
#include <array>
#include <cstdint>
#include <vector>

#include "NetlinkNotifyCorpus.h"
#include "Parity.h"
#include "netlink_route.h"
#include "rust_facade/NetlinkRoute.h"

using namespace brook::netlink_notify_corpus;
using brook::InterfaceView;
using brook::netlink_route_corpus::ReplyOutcome;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// Seed for the random calls compare mode adds ("NLNOTIF2").
constexpr uint64_t CompareSeed = 0x4e4c4e4f54494632ULL;
// Calls per random sequence on one reply.
constexpr uint64_t SequenceMinimumCalls = 2;
constexpr uint64_t SequenceMaximumCalls = 4;

// D1 (top of the file) for a single call on a fresh reply: nothing was written before it.
ReplyOutcome WithDeclaredDeviations(ReplyOutcome original) {
    if (!original.ok) original.written.clear();
    return original;
}

void CheckCall(brook::parity::ParityRun& run, const Call& call, const InterfaceView& view) {
    const ReplyOutcome cpp = RunCall<brook::RouteReply>(call, view);
    const ReplyOutcome rust = RunCall<brook::rust_facade::RouteReply>(call, view);
    if (!cpp.guardsIntact || !rust.guardsIntact) brook::parity::Fail("a reply wrote outside its buffer");
    Record inputs;
    EncodeInputs(inputs, call, view);
    CHECK_PARITY(run, inputs, EncodeCall(call, view, WithDeclaredDeviations(cpp)), EncodeCall(call, view, rust));
}

struct Step {
    Call call;
    InterfaceView view;
};

// Runs `steps` in order on one reply (capacity and limit from the first) and returns what it
// reported after each, buffer contents included.
template <class Reply>
std::vector<ReplyOutcome> RunSequence(const std::vector<Step>& steps) {
    const uint32_t capacity = steps.front().call.capacity;
    std::array<uint8_t, BufferBytes + 2> output;
    output.fill(Fill);
    Reply reply(output.data() + 1, capacity, steps.front().call.limit);
    std::vector<ReplyOutcome> outcomes;
    for (const Step& step : steps) {
        const Call& call = step.call;
        switch (call.op) {
        case LinkOperation: reply.link(call.type, call.flags, NotifySequence, NotifyPort, step.view, call.change); break;
        case AddressOperation: reply.address(call.type, call.flags, NotifySequence, NotifyPort, step.view); break;
        case RoutesOperation:
            reply.routes(call.type, call.flags, NotifySequence, NotifyPort, step.view, call.mainTable, call.localTable);
            break;
        }
        ReplyOutcome outcome;
        outcome.guardsIntact = output.front() == Fill && output[capacity + 1] == Fill;
        outcome.ok = reply.ok();
        outcome.size = reply.size();
        outcome.datagrams = reply.datagramCount();
        for (uint32_t i = 0; i <= outcome.datagrams + 1; ++i) outcome.offsets.push_back(reply.datagramOffset(i));
        uint32_t span = capacity;
        while (span && output[span] == Fill) --span;
        outcome.written.assign(output.begin() + 1, output.begin() + 1 + span);
        outcomes.push_back(outcome);
    }
    return outcomes;
}

// D1 for a sequence: once the reply fails, the buffer stays as the last successful step left it.
std::vector<ReplyOutcome> SequenceWithDeclaredDeviations(std::vector<ReplyOutcome> original) {
    Bytes lastGood;
    for (ReplyOutcome& outcome : original) {
        if (outcome.ok) lastGood = outcome.written;
        else outcome.written = lastGood;
    }
    return original;
}

void CheckSequence(brook::parity::ParityRun& run, const std::vector<Step>& steps) {
    const auto cpp = SequenceWithDeclaredDeviations(RunSequence<brook::RouteReply>(steps));
    const auto rust = RunSequence<brook::rust_facade::RouteReply>(steps);
    Record inputs, cppRecord, rustRecord;
    for (size_t i = 0; i < steps.size(); ++i) {
        if (!cpp[i].guardsIntact || !rust[i].guardsIntact) brook::parity::Fail("a reply wrote outside its buffer");
        EncodeInputs(inputs, steps[i].call, steps[i].view);
        cppRecord.U32(static_cast<uint32_t>(i));
        brook::netlink_route_corpus::EncodeReply(cppRecord, cpp[i]);
        rustRecord.U32(static_cast<uint32_t>(i));
        brook::netlink_route_corpus::EncodeReply(rustRecord, rust[i]);
    }
    CHECK_PARITY(run, inputs, cppRecord, rustRecord);
}

void Compare(brook::parity::ParityRun& run) {
    ForEachFixedCall([&](const Call& call, const InterfaceView& view) { CheckCall(run, call, view); });
    SplitMix64 golden(CorpusSeed);
    for (uint32_t i = 0; i < RandomCases; ++i)
        VisitRandomCall(golden, [&](const Call& call, const InterfaceView& view) { CheckCall(run, call, view); });
    SplitMix64 random(CompareSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t i = 0; i < count; ++i) {
        if (i % 2 == 0) {
            VisitRandomCall(random, [&](const Call& call, const InterfaceView& view) { CheckCall(run, call, view); });
            continue;
        }
        std::vector<Step> steps;
        const uint64_t calls =
            SequenceMinimumCalls + random.NextBelow(SequenceMaximumCalls - SequenceMinimumCalls + 1);
        for (uint64_t c = 0; c < calls; ++c)
            VisitRandomCall(random, [&](const Call& call, const InterfaceView& view) { steps.push_back({call, view}); });
        CheckSequence(run, steps);
    }
}

struct DecodedRecord {
    Call call;
    InterfaceView view;
    ReplyOutcome outcome;
};

// EncodeCall's inverse (NetlinkNotifyCorpus.h), for golden replay.
DecodedRecord Decode(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    DecodedRecord decoded{};
    const uint32_t op = reader.U32();
    if (op > RoutesOperation) brook::parity::Fail("golden record with an unknown operation");
    Call& call = decoded.call;
    call.op = static_cast<Operation>(op);
    call.type = static_cast<uint16_t>(reader.U32());
    call.flags = static_cast<uint16_t>(reader.U32());
    call.change = reader.U32();
    call.capacity = reader.U32();
    call.limit = reader.U32();
    call.mainTable = reader.Bool();
    call.localTable = reader.Bool();
    InterfaceView& view = decoded.view;
    view.index = reader.U32();
    view.flags = reader.U32();
    view.mtu = reader.U32();
    view.address = reader.U32();
    view.netmask = reader.U32();
    view.hardwareType = static_cast<uint16_t>(reader.U32());
    for (auto& byte : view.mac) byte = reader.U8();
    for (auto& c : view.name) c = static_cast<char>(reader.U8());
    view.gateway = reader.U32();
    view.operState = reader.U8();
    view.dynamic = reader.Bool();
    ReplyOutcome& outcome = decoded.outcome;
    outcome.ok = reader.Bool();
    outcome.size = reader.U32();
    outcome.datagrams = reader.U32();
    for (uint32_t i = 0; i <= outcome.datagrams + 1; ++i) outcome.offsets.push_back(reader.U32());
    const uint32_t written = reader.U32();
    for (uint32_t i = 0; i < written; ++i) outcome.written.push_back(reader.U8());
    if (reader.Remaining() != 0) brook::parity::Fail("golden record longer than its decoder expects");
    return decoded;
}

Record Replay(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    return EncodeCall(decoded.call, decoded.view,
                      RunCall<brook::rust_facade::RouteReply>(decoded.call, decoded.view));
}

// The golden record with D1 applied, after checking that the decoder reproduces it exactly.
Record GoldenWithDeclaredDeviations(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    if (EncodeCall(decoded.call, decoded.view, decoded.outcome).Bytes() != goldenRecord) {
        brook::parity::Fail("golden record does not survive Decode then Encode");
    }
    return EncodeCall(decoded.call, decoded.view, WithDeclaredDeviations(decoded.outcome));
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"netlink_notify", Compare, Replay}, GoldenWithDeclaredDeviations);
}
