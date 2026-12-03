#include "nv_dp_edid.h"
#include "nv_dp_rm.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace brook::nvdisp;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

struct SlowAux {
    uint8_t bytes[4][128]{};
    uint64_t elapsed = 0;
    unsigned delay = 650, offset = 0, segment = 0, stops = 0, segments = 0;
    unsigned chunk = 16;
    bool failSecondBlock = false;

    SlowAux(unsigned extensions)
    {
        for (unsigned i = 1; i < 7; ++i) bytes[0][i] = 0xff;
        bytes[0][126] = extensions;
        for (unsigned i = 1; i < 4; ++i) {
            bytes[i][0] = 2;
            bytes[i][1] = i;
        }
        for (auto& block : bytes) {
            uint8_t sum = 0;
            for (uint8_t byte : block) sum += byte;
            block[127] = uint8_t(0 - sum);
        }
    }

    int Xfer(unsigned op, unsigned address, uint8_t* data, uint32_t& size, uint32_t tries)
    {
        elapsed += delay;
        if (op == 1) {
            CHECK(!data && !size && tries == 1);
            ++stops;
            segment = 0;
            return 0;
        }
        CHECK(tries == 3);
        if (op == 4) {
            CHECK(size == 1);
            if (address == 0x30) {
                ++segments;
                segment = *data;
            } else {
                CHECK(address == 0x50);
                offset = *data;
            }
            return 0;
        }
        CHECK(op == 5 && address == 0x50 && size <= 16);
        const unsigned block = 2 * segment + offset / 128;
        CHECK(block < 4 && offset % 128 + size <= 128);
        if (failSecondBlock && block == 1) {
            failSecondBlock = false;
            return -11;
        }
        if (size > chunk) size = chunk;
        std::memcpy(data, bytes[block] + offset % 128, size);
        offset += size;
        return 0;
    }
};

static void TestEdid()
{
    SlowAux slow(1);
    slow.failSecondBlock = true;
    slow.chunk = 11;
    const auto two = ReadDpEdid(slow, [&] { return slow.elapsed; });
    CHECK(two.Valid() && two.block == 1 && slow.stops == 3 && !slow.segments);
    CHECK(slow.elapsed > 4000 && slow.elapsed < 32000);

    SlowAux extended(3);
    const auto four = ReadDpEdid(extended, [&] { return extended.elapsed; });
    CHECK(four.Valid() && four.block == 3 && four.hash != two.hash);
    CHECK(extended.segments == 2 && extended.stops == 4);

    SlowAux corrupt(1);
    corrupt.bytes[1][5] = 1;
    const auto invalid = ReadDpEdid(corrupt, [&] { return corrupt.elapsed; });
    CHECK(!invalid.Valid() && !std::strcmp(invalid.stage, "header-or-checksum"));
    CHECK(invalid.block == 1 && !invalid.hash && corrupt.stops == 3);

    SlowAux stalled(1);
    stalled.delay = 4000;
    const auto timeout = ReadDpEdid(stalled, [&] { return stalled.elapsed; });
    CHECK(!timeout.Valid() && !std::strcmp(timeout.stage, "budget") && stalled.stops == 1);
}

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
        CHECK(link.nextSample == 3000 && !link.losses && link.needEdid);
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

    TestEdid();

    DpReconnect recovery[2];
    CHECK(!recovery[0].CanTrain(0, false, 0));
    recovery[0].Remember(0x14, 4);
    CHECK(recovery[0].CanTrain(0, false, 0));
    CHECK(recovery[0].CanTrain(0, true, 99)); // no old identity to compare
    recovery[0].RememberEdid(10);
    recovery[0].RememberEdid(99);
    CHECK(recovery[0].CanTrain(0, false, 0)); // temporary EDID failure
    recovery[1].Remember(0x1e, 4);
    recovery[1].RememberEdid(11);
    CHECK(recovery[0].CanTrain(2000, true, 10) && !recovery[0].CanTrain(2000, true, 11));
    recovery[0].Attempt(2000, 1300);
    CHECK(!recovery[0].CanTrain(3999, true, 10) && recovery[0].CanTrain(4000, true, 10));
    CHECK(recovery[1].CanTrain(2000, true, 11));
    recovery[0].Attempt(4000, 0);
    recovery[0].Attempt(6000, 0);
    CHECK(!recovery[0].CanTrain(35999, true, 10));
    CHECK(recovery[0].CanTrain(36000, true, 10));
    CHECK(!recovery[0].Observe(true));
    CHECK(!recovery[0].Observe(false));
    CHECK(!recovery[0].Observe(true) && recovery[0].Observe(true));
    CHECK(!recovery[0].Observe(true) && recovery[0].CanTrain(5300, true, 10));
    recovery[0].Attempt(5300, 1300);
    CHECK(!recovery[0].CanTrain(5400, true, 10));
    recovery[0].NewDisconnect();
    CHECK(recovery[0].CanTrain(5400, true, 10) && !recovery[0].CanTrain(5400, true, 11));

    recovery[1].Attempt(2000, 0);
    CHECK(!recovery[1].NeedsRelink(DpLinkState::Trained));
    CHECK(recovery[1].NeedsRelink(DpLinkState::Untrained));
    recovery[1].streamPending = true;
    CHECK(recovery[1].NeedsRelink(DpLinkState::Trained));
    CHECK(!recovery[1].NeedsRelink(DpLinkState::Disconnected));
    CHECK(!recovery[1].Observe(true) && !recovery[1].Observe(true));
    recovery[1].streamPending = false;
    CHECK(!recovery[1].Observe(true) && recovery[1].Observe(true));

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

    const auto stream = DpRmSavedStream(1, 2, 1, 0xcafe0065, 0xfa012345, 0x08000015, 0x4000);
    CHECK(stream.head == 1 && stream.sor == 2 && stream.link == 0);
    CHECK(stream.enableOverride && !stream.mst && stream.enhancedFraming);
    CHECK(stream.hBlankSymbols == 0x65 && stream.vBlankSymbols == 0x012345);
    CHECK(stream.tuSize == 64 && stream.watermark == 0x15);
    CHECK(DpRmSavedStream(0, 1, 2, 0, 0, 0, 0).link == 1);
    uint32_t calls = 0;
    bool trainError = false, streamError = false;
    auto control = [&](uint32_t cmd, void* payload, uint32_t bytes) {
        if (++calls == 1) {
            CHECK(cmd == kRmDpCtrl && bytes == sizeof(train));
            static_cast<DpRmCtrl*>(payload)->error = trainError;
            return true;
        }
        CHECK(calls == 2 && cmd == kRmDpConfigStream && bytes == sizeof(stream));
        CHECK(static_cast<DpRmStream*>(payload)->head == 1);
        return !streamError;
    };
    auto params = train;
    const char* stage = nullptr;
    CHECK(DpRmRestoreLink(control, params, stream, stage) && calls == 2);
    calls = 0; trainError = true;
    CHECK(!DpRmRestoreLink(control, params, stream, stage) && calls == 1);
    calls = 0; trainError = false; streamError = true;
    CHECK(!DpRmRestoreLink(control, params, stream, stage) && calls == 2);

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
