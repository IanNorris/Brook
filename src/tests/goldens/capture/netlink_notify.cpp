// golden-source: src/kernel/src/netlink_route.h
// golden-source: src/tests/rust_parity/netlink_route/NetlinkRouteCorpus.h
// golden-source: src/tests/rust_parity/netlink_route/NetlinkNotifyCorpus.h
// Multicast notification encoders (syscall_socket.cpp calls them directly): link() with a change
// mask, address() and routes() with the Del types, and routes() with both tables. They live in their
// own golden because netlink_route.bin is already over the 2 MB cap and its records must not change.
// Inputs and record layout live in NetlinkNotifyCorpus.h, shared with parity_netlink_notify.
#include <cassert>
#include <cstdint>

#include "GoldenWriter.h"
#include "NetlinkNotifyCorpus.h"
#include "netlink_route.h"

using namespace brook;
using namespace brook::golden;
using namespace brook::netlink_notify_corpus;

namespace {

void Capture(GoldenWriter& out, const Call& call, const InterfaceView& view)
{
    const auto outcome = RunCall<RouteReply>(call, view);
    assert(outcome.guardsIntact);
    out.Add(EncodeCall(call, view, outcome));
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    ForEachFixedCall([&](const Call& call, const InterfaceView& view) { Capture(out, call, view); });
    SplitMix64 random(CorpusSeed);
    for (uint32_t i = 0; i < RandomCases; ++i)
        VisitRandomCall(random, [&](const Call& call, const InterfaceView& view) { Capture(out, call, view); });
    out.WriteTo(argv[2]);
}
