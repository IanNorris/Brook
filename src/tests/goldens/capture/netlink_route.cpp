// golden-source: src/kernel/src/netlink_route.h
// golden-source: src/tests/rust_parity/netlink_route/NetlinkRouteCorpus.h
// Inputs and record layout live in NetlinkRouteCorpus.h, shared with parity_netlink_route.
#include <cassert>
#include <cstdint>

#include "GoldenWriter.h"
#include "NetlinkRouteCorpus.h"
#include "netlink_route.h"

using namespace brook;
using namespace brook::golden;
using namespace brook::netlink_route_corpus;

namespace {

void Capture(GoldenWriter& out, const BuildCase& c)
{
    const BuildOutcome outcome = RunBuild<RouteReply>(c);
    assert(outcome.reply.guardsIntact);
    out.Add(EncodeBuild(c, outcome));
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    ForEachFixedCase([&](const BuildCase& c) { Capture(out, c); });
    SplitMix64 random(CorpusSeed);
    for (uint32_t i = 0; i < RandomCases; ++i) Capture(out, RandomCase(random, i));
    out.WriteTo(argv[2]);
}
