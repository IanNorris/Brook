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

struct SourceIo {
    static constexpr uint32_t kHead0 = 0x800, kHead1 = 0x1000;
    static constexpr uint32_t kStart = 0x80000000;
    struct Head {
        uint32_t clock = 0x14u << 18, control = 0x000f4001;
        uint32_t sor = 1, lanePower = 0xf, laneSequence = 0, pattern = DpSourcePatternVideo;
        unsigned writes = 0;
    } heads[2];
    bool complete = true;
    bool driftClockDuringLaneSequence = false;
    unsigned waitedUs = 0;

    uint32_t& Reg(uint32_t address, unsigned& head)
    {
        for (head = 0; head < 2; ++head) {
            const uint32_t sor = head ? kHead1 : kHead0;
            const uint32_t link = sor + (head ? 0 : 0x80);
            auto& h = heads[head];
            if (address == 0x612300 + sor) return h.clock;
            if (address == 0x61c10c + link) return h.control;
            if (address == 0x61c004 + sor) return h.sor;
            if (address == 0x61c130 + link) return h.lanePower;
            if (address == 0x61c034 + sor) return h.laneSequence;
            if (address == (head ? 0x61c110u : 0x61c12cu) + sor) return h.pattern;
        }
        CHECK(false);
        return heads[0].sor;
    }
    uint32_t rd(uint32_t address)
    {
        if (address == 0x61c030 + kHead0 || address == 0x61c030 + kHead1) return 0;
        unsigned head = 0;
        return Reg(address, head);
    }
    void wr(uint32_t address, uint32_t value)
    {
        unsigned head = 0;
        auto& reg = Reg(address, head);
        ++heads[head].writes;
        reg = value;
    }
    void udelay(unsigned us)
    {
        waitedUs += us;
        if (complete) {
            for (auto& head : heads) {
                head.sor &= ~kStart;
                if ((head.laneSequence & kStart) && driftClockDuringLaneSequence)
                    head.clock = 0xau << 18;
                head.laneSequence &= ~kStart;
            }
        }
    }
};

static void TestLiveHotplugSource()
{
    uint8_t caps[16]{0x12, 0x14, 0xc4, 1};
    CHECK(DpReceiverSupportsLiveSst(caps, 0x14, 4, true));
    caps[2] &= ~0x80u;
    CHECK(!DpReceiverSupportsLiveSst(caps, 0x14, 4, true));
    caps[2] |= 0x80u;
    caps[1] = 0xa;
    CHECK(!DpReceiverSupportsLiveSst(caps, 0x14, 4, true));
    caps[1] = 0x14;
    caps[0x0d] = 1;
    CHECK(!DpReceiverSupportsLiveSst(caps, 0x14, 4, true));

    SourceIo io;
    bool attached = true, hpd = true, held = false, isolated = true, drained = true;
    uint64_t epoch = 8;
    const auto current = [&] {
        return DpLiveRecoveryCurrent(true, attached, hpd, held, drained, isolated, epoch, 8);
    };
    const auto head0 = [&] { return PrepareDpLiveSource(io, current, 1, 2, 0x14, 4, true); };
    const auto head1 = [&] { return PrepareDpLiveSource(io, current, 2, 1, 0x14, 4, true); };
    CHECK(head0() == DpLiveSourceResult::Ready && !io.heads[0].writes);
    io.heads[0].sor = 0;
    io.heads[0].lanePower = 0x2000;
    // Standby peer, absent sink, detached route, a stale epoch, and a sibling
    // sharing the SOR all forbid any source mutation.
    held = true;
    CHECK(head0() == DpLiveSourceResult::Stale);
    held = false; hpd = false;
    CHECK(head0() == DpLiveSourceResult::Stale);
    hpd = true; attached = false;
    CHECK(head0() == DpLiveSourceResult::Stale);
    attached = true; epoch = 9;
    CHECK(head0() == DpLiveSourceResult::Stale);
    epoch = 8; isolated = false;
    CHECK(head0() == DpLiveSourceResult::Stale);
    isolated = true; drained = false;
    CHECK(head0() == DpLiveSourceResult::Stale);
    drained = true;
    CHECK(!io.heads[0].writes && !io.heads[1].writes);
    io.heads[0].control = 0x34001; // Saved four lanes must not hide live x2 state.
    CHECK(head0() == DpLiveSourceResult::ConfigMismatch && !io.heads[0].writes);
    io.heads[0].control = 0xf4001;
    CHECK(head0() == DpLiveSourceResult::Restored);
    CHECK(io.heads[0].writes == 3 && io.heads[0].sor == 1 && io.heads[0].lanePower == 0x200f);
    CHECK(!io.heads[1].writes && head1() == DpLiveSourceResult::Ready);
    io.heads[1].lanePower = 0;
    CHECK(head1() == DpLiveSourceResult::Restored && io.heads[1].writes == 2);
    CHECK(io.heads[0].writes == 3);

    io.heads[0].sor = 0;
    io.complete = false;
    const auto began = io.waitedUs;
    CHECK(head0() == DpLiveSourceResult::PowerTimeout && io.waitedUs - began == 1000);
    CHECK(io.heads[0].writes == 4 && io.heads[1].writes == 2);
    CHECK(head0() == DpLiveSourceResult::Busy && io.heads[0].writes == 4);

    io.complete = true;
    io.driftClockDuringLaneSequence = true;
    io.heads[1].lanePower = 0;
    CHECK(head1() == DpLiveSourceResult::ConfigMismatch);
    CHECK(!ReadDpLiveSource(io, 2, 1).Ready(0x14, 4, true) && io.heads[0].writes == 4);

    const uint8_t updateWithoutLock[6] = {0, 0, 0x80};
    CHECK(!DpLinkTrained(updateWithoutLock, 4));
}

static void TestInjectedPatternRecovery()
{
    SourceIo io;
    io.heads[0].pattern = 0x50505050;
    io.heads[1].pattern = 0x10101010;
    const uint32_t patternReg = DpSourcePatternRegister(1, 2);
    CHECK(patternReg == 0x61c92c && DpSourcePatternRegister(2, 1) == 0x61d110);
    CHECK(ReadDpLiveSource(io, 1, 2).VideoReady(0x14, 4, true));
    const uint32_t before = io.rd(patternReg);
    io.wr(patternReg, (before & ~DpSourcePatternMask) | DpSourcePatternTps1);
    CHECK(io.heads[0].pattern == 0x41414141 && io.heads[0].writes == 1 && !io.heads[1].writes);
    CHECK(ReadDpLiveSource(io, 2, 1).VideoReady(0x14, 4, true));
    const auto tps1 = ReadDpLiveSource(io, 1, 2);
    CHECK(tps1.Ready(0x14, 4, true) && !tps1.VideoReady(0x14, 4, true));
    CHECK(DpSourcePatternIs(0x41414141, DpSourcePatternTps1, 4));
    CHECK(DpSourcePatternIs(0x00005050, DpSourcePatternVideo, 2));
    CHECK(!DpSourcePatternIs(0x00005050, DpSourcePatternVideo, 4));
    CHECK(!DpSourcePatternIs(0x50504150, DpSourcePatternVideo, 4));
    CHECK(!DpSourcePatternIs(0x50505050, DpSourcePatternVideo, 0));

    DpLinkWatch watch;
    DpReconnect recovery;
    recovery.Remember(0x14, 4);
    CHECK(watch.Sample(0, DpLinkState::Trained, false));
    recovery.InjectedUnlink(10);
    const uint8_t lingeringLock[6]{0x77, 0x77, 1};
    CHECK(DpLinkTrained(lingeringLock, 4));
    CHECK(!watch.Sample(10, DpLinkState::Trained, false) && !watch.losses && !watch.reconnects);
    CHECK(recovery.paused && recovery.NeedsRelink(watch.state) && recovery.CanTrain(10, false, 0));
    CHECK(!recovery.Observe(10, tps1.VideoReady(0x14, 4, true)));
    recovery.Attempt(10, 0);
    recovery.RestoreOutcome(false, false);
    recovery.InjectedUnlink(11);
    CHECK(recovery.attempts == 1 && !recovery.CanTrain(11, false, 0));
    CHECK(recovery.NeedsRelink(watch.state) && !recovery.Observe(11, tps1.VideoReady(0x14, 4, true)));
    recovery.Attempt(2010, 0);
    recovery.RestoreOutcome(true, false);
    CHECK(!recovery.Observe(2010, tps1.VideoReady(0x14, 4, true)));
    io.heads[0].pattern = 0x50505050;
    const bool video = ReadDpLiveSource(io, 1, 2).VideoReady(0x14, 4, true);
    CHECK(video && !recovery.Observe(2020, video) && recovery.Observe(4020, video));
    CHECK(!recovery.paused && !watch.losses && !watch.reconnects);

    recovery.InjectedUnlink(5000);
    // No attempt completed after a stale route. Two fresh video-ready
    // samples can retire synthetic state once the committed route returns.
    CHECK(!recovery.Observe(5000, false) && recovery.NeedsRelink(watch.state));
    CHECK(!recovery.Observe(6000, video) && !recovery.NeedsRelink(watch.state));
    CHECK(!recovery.Observe(7000, video) && recovery.Observe(8000, video));
    CHECK(!recovery.injectedPending && !recovery.paused && !recovery.attempts);
}

static void TestRecoveryTrace()
{
    DpRecoveryTrace trace;
    CHECK(!trace.Request(0, 100) && !trace.FreshFrame(0, 10, true));
    trace.Enable(true);
    CHECK(trace.generation == 1 && trace.Request(0, 100) == 1);
    CHECK(trace.Request(1, 100) == 2);
    CHECK(!trace.Request(0, 101));
    CHECK(trace.Request(0, 350) == 3);
    trace.AwaitFrame(0, 100);
    CHECK(!trace.FreshFrame(1, 101, true));  // the active sibling did not rejoin
    CHECK(!trace.FreshFrame(0, 100, true));  // old front
    CHECK(!trace.FreshFrame(0, 101, false)); // a paused output may retire an old arm
    CHECK(trace.FreshFrame(0, 102, true) && !trace.FreshFrame(0, 103, true));
    trace.AwaitFrame(1, 50);
    CHECK(trace.FreshFrame(1, 51, true));
    CHECK(trace.heads[0].frames == 1 && trace.heads[1].frames == 1);
    for (unsigned i = 3; i < DpRecoveryTrace::MaxRequests; ++i)
        CHECK(trace.Request(i % 2, i * 500) == i + 1);
    CHECK(!trace.Request(0, 60000));
    for (unsigned i = 1; i < DpRecoveryTrace::MaxFramesPerHead; ++i) {
        trace.AwaitFrame(0, 1000 + i);
        CHECK(trace.FreshFrame(0, 1001 + i, true));
    }
    trace.AwaitFrame(0, 2000);
    CHECK(!trace.FreshFrame(0, 2001, true));
    trace.Enable(false);
    trace.AwaitFrame(1, 2000);
    CHECK(!trace.Request(1, 70000) && !trace.FreshFrame(1, 2001, true));
    trace.Enable(true);
    CHECK(trace.generation == 2 && trace.Request(1, 70000) == 1 &&
          !trace.heads[0].frames && !trace.heads[1].frames);
    trace.Enable(true);
    CHECK(trace.requests == 1); // repeating on does not refill a running trace
}

static void TestNativeRecovery()
{
    DpReconnect native;
    native.Remember(0x14, 4);
    native.RememberEdid(17);
    native.Pause();
    // RM sees no active head and never touches a trained native stream.
    for (unsigned i = 0; i < DpReconnect::MaxAttempts; ++i) {
        native.Attempt(native.nextAttempt, 0);
        native.RestoreOutcome(false, DpRmMayChangeStream(kRmGetActive));
    }
    CHECK(native.Exhausted() && !native.NeedsRelink(DpLinkState::Trained));
    CHECK(!native.Observe(200000, native.SinkMatches(true, 18)));
    CHECK(!native.Observe(202000, native.SinkMatches(true, 17)));
    CHECK(native.Observe(204000, native.SinkMatches(true, 17)));
    CHECK(!native.paused && !native.Exhausted());

    // A real failed mutation remains unresolved, even if a later lookup
    // refuses and the sink has since reported lane lock.
    native.Pause();
    native.RestoreOutcome(false, DpRmMayChangeStream(kRmDpCtrl));
    native.RestoreOutcome(false, DpRmMayChangeStream(kRmGetOutput));
    CHECK(native.NeedsRelink(DpLinkState::Trained) && !native.Observe(400000, true));
    native.RestoreOutcome(true, DpRmMayChangeStream(kRmDpConfigStream));
    CHECK(!native.Observe(400001, true) && native.Observe(402001, true));
}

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
    TestLiveHotplugSource();
    TestInjectedPatternRecovery();
    TestRecoveryTrace();
    TestNativeRecovery();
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
    CHECK(heads[0].BlocksPresent() && !heads[1].BlocksPresent());
    CHECK(heads[1].Sample(2000, DpLinkState::Disconnected, false));
    CHECK(heads[1].Sample(3000, DpLinkState::Unreadable, false));
    CHECK(heads[1].needEdid && heads[1].losses == 1);
    CHECK(!heads[1].BlocksPresent() && heads[1].nextSample == 3100);
    CHECK(!heads[1].Sample(3100, DpLinkState::Unreadable, false));
    CHECK(heads[1].BlocksPresent());
    CHECK(heads[1].Sample(3200, DpLinkState::Trained, false));
    CHECK(!heads[1].BlocksPresent());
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
    auto& dark = recovery[0];
    auto& healthy = recovery[1];
    CHECK(!dark.CanTrain(0, false, 0));
    dark.Remember(0x14, 4);
    dark.RememberEdid(10);
    dark.RememberEdid(99);
    CHECK(dark.CanTrain(0, false, 0)); // temporary EDID failure
    CHECK(!dark.CanTrain(0, true, 11));
    healthy.Remember(0x1e, 4);
    healthy.RememberEdid(11);
    dark.Pause();
    CHECK(dark.paused && !healthy.paused);
    CHECK(dark.NeedsRelink(DpLinkState::Untrained));
    CHECK(dark.NeedsRelink(DpLinkState::Unreadable));
    CHECK(!dark.NeedsRelink(DpLinkState::Disconnected));

    dark.Attempt(2000, 3000);
    CHECK(dark.paused && !dark.CanTrain(4999, true, 10) && dark.CanTrain(5000, true, 10));
    dark.Attempt(5000, 0);
    CHECK(dark.paused && !dark.CanTrain(14999, true, 10) && dark.CanTrain(15000, true, 10));
    dark.Attempt(15000, 0);
    CHECK(dark.paused && !dark.CanTrain(44999, true, 10) && dark.CanTrain(45000, true, 10));
    dark.Attempt(45000, 0);
    CHECK(dark.paused && dark.Exhausted() && !dark.CanTrain(1000000, true, 10));
    CHECK(!healthy.attempts && !healthy.paused && healthy.CanTrain(45000, true, 11));

    dark.RequestManual(50000);
    CHECK(dark.manualPending && !dark.attempts && dark.paused);
    CHECK(dark.NeedsRelink(DpLinkState::Trained) && dark.CanTrain(50000, true, 10));
    CHECK(!dark.Observe(50000, true));
    dark.Attempt(50010, 4000);
    CHECK(!dark.manualPending && dark.paused);
    dark.streamPending = true;
    CHECK(dark.NeedsRelink(DpLinkState::Trained));
    CHECK(!dark.Observe(53000, true) && !dark.Observe(55000, true));
    dark.RequestManual(51000);
    CHECK(!dark.CanTrain(54009, true, 10) && dark.CanTrain(54010, true, 10));
    dark.Attempt(54010, 0);
    dark.streamPending = false;
    CHECK(!dark.Observe(55000, true) && dark.paused);
    CHECK(!dark.Observe(57000, false));
    CHECK(!dark.Observe(58000, true) && !dark.Observe(58001, true));
    CHECK(dark.paused && dark.Observe(60000, true));
    CHECK(!dark.paused && !dark.attempts && !dark.NeedsRelink(DpLinkState::Trained));
    CHECK(!dark.Observe(62000, true)); // one repaint
    CHECK(!dark.CanTrain(62000, true, 11));

    dark.Pause();
    for (unsigned i = 0; i < DpReconnect::MaxAttempts; ++i) {
        CHECK(dark.CanTrain(dark.nextAttempt, true, 10));
        dark.Attempt(dark.nextAttempt, 0);
    }
    const auto next = dark.nextAttempt;
    dark.ObservePlug(next - 100, true);
    CHECK(dark.Exhausted() && !dark.CanTrain(next - 1, true, 10));
    dark.ObservePlug(next, false);
    CHECK(dark.CanTrain(next, true, 10) && dark.paused);
    CHECK(!healthy.paused);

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
    uint32_t plug = 0;
    CHECK(DpRmEventMask(event, sizeof(event), 0x22, 0x33, 0x44, &plug) == 12);
    CHECK(plug == 4);
    CHECK(!DpRmEventMask(event, sizeof(event) - 1, 0x22, 0x33, 0x44));
    CHECK(!DpRmEventMask(event, sizeof(event), 0x23, 0x33, 0x44));
    event[4] = 0x44; event[24] = 4;
    CHECK(DpRmEventMask(event, 36, 0x22, 0x33, 0x44, &plug) == 4);
    CHECK(!plug); // an IRQ may resample a link but cannot rearm its budget
    puts("NV_DP_LINK_WATCH_PASS lane status, two-head retries, EDID, RM route, train and events");
}
