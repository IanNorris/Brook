#include "nv_dp_link_watch.h"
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
    puts("NV_DP_LINK_WATCH_PASS lane status, independent heads, silent loss, reconnect and EDID");
}
