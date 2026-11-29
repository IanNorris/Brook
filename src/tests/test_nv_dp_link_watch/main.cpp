#include "nv_dp_link_watch.h"
#include "nv_dp_rm.h"
#include <cstdio>
#include <cstdlib>

using namespace brook::nvdisp;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

int main()
{
    const uint8_t down[6]{}, one[6]{0x07, 0, 1}, two[6]{0x77, 0, 1}, four[6]{0x77, 0x77, 1};
    const uint8_t noAlign[6]{0x77, 0x77, 0}, noSymbol[6]{0x77, 0x37, 1};
    CHECK(!DpLinkTrained(down, 4) && DpLinkTrained(one, 1));
    CHECK(!DpLinkTrained(one, 2) && DpLinkTrained(two, 2));
    CHECK(DpLinkTrained(four, 4) && !DpLinkTrained(four, 0));
    CHECK(!DpLinkTrained(noAlign, 4) && !DpLinkTrained(noSymbol, 4));
    DpLinkWatch heads[2];
    for (auto& link : heads) {
        CHECK(link.Sample(1000, DpLinkState::Trained, false));
        CHECK(link.nextSample == 2000 && !link.losses && link.needEdid);
        CHECK(!link.Edid(10));
    }
    // A KVM may never lower HPD. Detect the silent lane loss.
    CHECK(heads[0].Sample(2000, DpLinkState::Untrained, false));
    CHECK(heads[0].losses == 1 && heads[1].losses == 0);
    CHECK(heads[1].Sample(2000, DpLinkState::Disconnected, false));
    CHECK(heads[1].Sample(3000, DpLinkState::Unreadable, false));
    CHECK(heads[1].needEdid && heads[1].losses == 1);
    CHECK(heads[0].Sample(3000, DpLinkState::Trained, true));
    CHECK(!heads[0].Sample(4000, DpLinkState::Trained, true));
    CHECK(heads[0].sinkUpdates == 1 && heads[0].reconnects == 1);
    CHECK(heads[0].Edid(11) && heads[0].edidChanges == 1);
    CHECK(!heads[1].Edid(10) && heads[1].edidChanges == 0);
    uint8_t edid[128]{};
    CHECK(!DpEdidBlockValid(edid, true));
    for (unsigned i = 1; i < 7; ++i) edid[i] = 0xff;
    edid[127] = 6;
    CHECK(DpEdidBlockValid(edid, true));
    edid[50] = 1;
    CHECK(!DpEdidBlockValid(edid, true));

    DpReconnect recovery[2];
    recovery[0].Remember(10, 0x14, 4);
    recovery[1].Remember(11, 0x1e, 4);
    CHECK(recovery[0].CanTrain(2000, 10) && !recovery[0].CanTrain(2000, 11));
    recovery[0].Attempt(2000, 1300);
    CHECK(!recovery[0].CanTrain(3299, 10) && recovery[0].CanTrain(3300, 10));
    CHECK(recovery[1].CanTrain(2000, 11));
    recovery[0].Attempt(3300, 0);
    recovery[0].Attempt(4300, 0);
    CHECK(!recovery[0].CanTrain(5300, 10));
    CHECK(!recovery[0].Observe(true));
    CHECK(!recovery[0].Observe(false));
    CHECK(!recovery[0].Observe(true) && recovery[0].Observe(true));
    CHECK(!recovery[0].Observe(true) && recovery[0].CanTrain(5300, 10));
    recovery[0].Attempt(5300, 1300);
    CHECK(!recovery[0].CanTrain(5400, 10));
    recovery[0].NewDisconnect();
    CHECK(recovery[0].CanTrain(5400, 10) && !recovery[0].CanTrain(5400, 11));

    DpRmActive active{0, 1, 0, 8};
    DpRmOutput route{};
    route.displayId = 8;
    route.index = 2;
    route.type = 2;
    route.protocol = 8;
    CHECK(DpRmRouteMatches(active, route, 2, 1));
    CHECK(!DpRmRouteMatches(active, route, 1, 2));
    route.dynamic = 1;
    CHECK(!DpRmRouteMatches(active, route, 2, 1));
    CHECK(DpLinkConfigValid(0x14, 4) && !DpLinkConfigValid(0, 4));
    const auto train = DpRmTrainSink(8, 0x14, 4, 0xa0, 0);
    CHECK(train.displayId == 8 && train.data == 0x1404);
    CHECK(train.command == ((1u << 13) | (1u << 10) | (1u << 7) | 3u));

    uint8_t event[40]{};
    event[0] = 0x22; event[4] = 0x33; event[24] = 8;
    event[29] = 4; event[33] = 8;
    CHECK(DpRmEventMask(event, sizeof(event), 0x22, 0x33, 0x44) == 12);
    CHECK(!DpRmEventMask(event, sizeof(event) - 1, 0x22, 0x33, 0x44));
    CHECK(!DpRmEventMask(event, sizeof(event), 0x23, 0x33, 0x44));
    event[4] = 0x44; event[24] = 4;
    CHECK(DpRmEventMask(event, 36, 0x22, 0x33, 0x44) == 4);
    puts("NV_DP_LINK_WATCH_PASS lane status, two-head retries, EDID, RM route, train and events");
}
