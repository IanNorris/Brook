#include <cassert>
#include <cstdio>
#include <cstdint>
#include "usb_uac2.h"
using namespace brook;

// Configuration descriptor captured from an Audient EVO4 (2708:0006).
static const uint8_t kEvo4[] = {
    0x09, 0x02, 0xd6, 0x01, 0x04, 0x01, 0x00, 0x80, 0xfa, 0x08, 0x0b, 0x00, 0x03, 0x01, 0x00, 0x20,
    0x00, 0x09, 0x04, 0x00, 0x00, 0x01, 0x01, 0x01, 0x20, 0x03, 0x09, 0x24, 0x01, 0x00, 0x02, 0x08,
    0x00, 0x01, 0x01, 0x08, 0x24, 0x0a, 0x29, 0x03, 0x07, 0x00, 0x09, 0x08, 0x24, 0x0b, 0x28, 0x01,
    0x29, 0x03, 0x08, 0x11, 0x24, 0x02, 0x02, 0x01, 0x01, 0x00, 0x28, 0x04, 0x00, 0x00, 0x00, 0x00,
    0x0b, 0x00, 0x00, 0x06, 0x1a, 0x24, 0x06, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00,
    0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x24,
    0x03, 0x14, 0x01, 0x03, 0x00, 0x3b, 0x28, 0x00, 0x00, 0x00, 0x10, 0x24, 0x09, 0x3b, 0x00, 0x00,
    0x01, 0x38, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x00, 0x11, 0x24, 0x02, 0x01, 0x01, 0x02,
    0x00, 0x28, 0x04, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x10, 0x24, 0x09, 0x3a, 0x00,
    0x00, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x1a, 0x24, 0x06, 0x0b, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
    0x0c, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x24, 0x03, 0x16, 0x01, 0x01, 0x00, 0x3c, 0x28, 0x00, 0x00,
    0x07, 0x11, 0x24, 0x09, 0x32, 0x00, 0x00, 0x02, 0x0b, 0x0a, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x10, 0x24, 0x04, 0x3c, 0x01, 0x32, 0x02, 0x00, 0x00, 0x00, 0x00, 0x13, 0xff, 0xff,
    0x00, 0x00, 0x11, 0x24, 0x09, 0x38, 0x00, 0x00, 0x02, 0x0b, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10, 0x24, 0x09, 0x39, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x07, 0x05, 0x83, 0x03, 0x06, 0x00, 0x08, 0x10, 0x24, 0x09, 0x3e, 0x00, 0x00,
    0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x04, 0x01, 0x00, 0x00, 0x01,
    0x02, 0x20, 0x04, 0x09, 0x04, 0x01, 0x01, 0x02, 0x01, 0x02, 0x20, 0x04, 0x10, 0x24, 0x01, 0x02,
    0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x06, 0x24, 0x02, 0x01,
    0x04, 0x18, 0x07, 0x05, 0x01, 0x05, 0xd0, 0x00, 0x01, 0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x08,
    0x00, 0x07, 0x05, 0x81, 0x11, 0x04, 0x00, 0x04, 0x09, 0x04, 0x01, 0x02, 0x02, 0x01, 0x02, 0x20,
    0x04, 0x10, 0x24, 0x01, 0x02, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00,
    0x0b, 0x06, 0x24, 0x02, 0x01, 0x02, 0x10, 0x07, 0x05, 0x01, 0x05, 0x68, 0x00, 0x01, 0x08, 0x25,
    0x01, 0x00, 0x00, 0x02, 0x08, 0x00, 0x07, 0x05, 0x81, 0x11, 0x04, 0x00, 0x04, 0x09, 0x04, 0x02,
    0x00, 0x00, 0x01, 0x02, 0x20, 0x05, 0x09, 0x04, 0x02, 0x01, 0x01, 0x01, 0x02, 0x20, 0x05, 0x10,
    0x24, 0x01, 0x16, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x06,
    0x24, 0x02, 0x01, 0x04, 0x18, 0x07, 0x05, 0x82, 0x05, 0xd0, 0x00, 0x01, 0x08, 0x25, 0x01, 0x00,
    0x00, 0x02, 0x08, 0x00, 0x09, 0x04, 0x03, 0x00, 0x00, 0xfe, 0x01, 0x01, 0x0a, 0x09, 0x21, 0x07,
    0xfa, 0x00, 0x40, 0x00, 0x10, 0x01
};

int main()
{
    static_assert(sizeof(kEvo4) == 470, "captured length");
    Uac2Playback p{};
    assert(Uac2ParsePlayback(kEvo4, sizeof(kEvo4), 16, p));
    assert(p.controlInterface == 0 && p.streamInterface == 1 && p.alternate == 2);
    assert(p.clockId == 41 && p.terminalId == 2 && p.featureId == 10 && p.featureChannels == 4);
    assert(p.featureVolumeMask == 0x1e && p.featureVolumeWriteMask == 0x1e && p.featureMuteMask == 0);
    assert(Uac2StereoVolumeChannels(p.featureVolumeWriteMask) == 6);
    assert(Uac2StereoVolumeChannels(0x19) == 1 && Uac2StereoVolumeChannels(0x18) == 0);
    assert(p.noticeEp == 0x83 && p.noticeMaxPacket == 6 && p.noticeInterval == 8);
    uint8_t notice[] = {0, 1, 2, 2, 0, 10};
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 0) == 4);
    assert(Uac2FeatureNotice(p, notice, 5, 6, 0) == 0);
    notice[3] = 1;
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 0) == 0);
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 6) == (4u << Uac2MuteNoticeShift));
    notice[3] = 2;
    notice[2] = 4; // loopback
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 0) == 0);
    notice[1] = 3; notice[2] = 0; notice[3] = 0; // unit memory change
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 0) == 6);
    notice[5] = 11; // capture feature unit
    assert(Uac2FeatureNotice(p, notice, sizeof(notice), 6, 0) == 0);
    constexpr uint8_t evoMinWire[] = {0x00, 0x81};
    constexpr uint8_t evoCapWire[] = {0x00, 0xec};
    constexpr uint8_t evoMaxWire[] = {0x00, 0x00};
    constexpr auto min = Uac2VolumeFromLe(evoMinWire);
    constexpr auto cap = Uac2VolumeFromLe(evoCapWire);
    constexpr auto deviceMax = Uac2VolumeFromLe(evoMaxWire);
    static_assert(min == -127 * 256 && cap == Uac2MixerLimitQ8 && deviceMax == 0);
    assert(Uac2VolumePercent(min, min, cap) == 0);
    assert(Uac2VolumePercent(cap, min, cap) == 100);
    assert(Uac2VolumePercent(deviceMax, min, cap) == 100);
    assert(Uac2VolumeQ8(0, min, cap) == cap); // maximum SET_CUR stays capped
    assert(Uac2VolumePercent(-21 * 256, min, cap) == 89);
    assert(Uac2VolumePercent(-26 * 256, min, cap) == 50);
    assert(Uac2VolumePercent(-40 * 256, min, cap) == 10);
    assert(Uac2VolumePercent(-60 * 256, min, cap) == 1);
    assert(Uac2VolumePercent(-70 * 256, min, cap) == 0);
    uint32_t prior = 0;
    for (int32_t q8 = min; q8 <= deviceMax; ++q8) {
        const uint32_t percent = Uac2VolumePercent(int16_t(q8), min, cap);
        assert(percent >= prior && percent <= 100);
        prior = percent;
    }
    Uac2VolumeReadback left{}, right{};
    left.Wrote(cap, 1000);
    right.Wrote(cap, 1000);
    assert(!left.Changed(cap, cap, 256, 1001));
    // Apply may be rounded. Neither the rounded readback nor the delayed
    // exact echo is interpreted as a user change.
    right.Confirm(cap - 64, 256);
    assert(!right.Changed(cap - 64, cap, 256, 1001));
    assert(!right.Changed(cap, cap, 256, 1080));
    // A real change on either channel can arrive in the same interval.
    assert(left.Changed(-21 * 256, cap, 256, 1002));
    assert(!left.Changed(-21 * 256, cap, 256, 1003));
    right.Wrote(cap, 1200);
    right.Confirm(-40 * 256, 256); // unrelated immediate readback
    assert(right.Changed(-40 * 256, cap, 256, 1201));
    left.Wrote(cap, 1300);
    assert(left.Changed(cap + 1, cap, 256, 1301)); // never suppress an over-cap reading
    assert(left.Changed(deviceMax, cap, 256, 1302));
    right.Wrote(cap, 1400);
    assert(right.Changed(cap - 64, cap, 256, 1501)); // rounding window expired
    // int29b trace: a saved 25% became 75% (measured -5760) then 56%.
    // Replay those levels in the driver write policy. The 56% read is
    // reconstructed from its logged percent. Neither turn issues SET_CUR,
    // so no subsequent write can cause the observed snap back to 89%.
    Uac2VolumeReadback evo{};
    Uac2VolumeWritePlan writes;
    uint32_t saved = 25;
    unsigned transfers = 0;
    const auto noticeVolume = [&](int16_t q8, uint64_t at) {
        if (!evo.Changed(q8, cap, 256, at)) return;
        saved = Uac2VolumePercent(q8, min, cap);
        writes.Knob(cap, q8 > cap);
        if (writes.pending) {
            assert(writes.target == cap);
            ++transfers;
            evo.Wrote(writes.target, at);
            evo.Confirm(cap, 256);
            writes.Set(writes.target, false);
        }
    };
    noticeVolume(-5760, 1900);
    assert(saved == 75 && transfers == 0);
    noticeVolume(cap - 1280, 1920);
    assert(saved == 56 && transfers == 0);
    noticeVolume(deviceMax, 2000);
    assert(saved == 100 && transfers == 1);
    noticeVolume(cap, 2001);
    assert(saved == 100 && transfers == 1);
    noticeVolume(cap - 1280, 2020);
    noticeVolume(cap, 2040); // delayed correction echo after new movement
    assert(saved == 56 && transfers == 1);
    evo = {};
    assert(evo.Changed(deviceMax, cap, 256, 2000));
    evo.Wrote(cap, 2001);
    evo.Confirm(cap, 256);
    assert(!evo.Changed(cap, cap, 256, 2002));
    const int16_t down[] = {-5760, -6399, -7424};
    uint32_t previous = 100;
    for (auto q8 : down) {
        assert(evo.Changed(q8, cap, 256, 2020));
        const auto next = Uac2VolumePercent(q8, min, cap);
        assert(next < previous && q8 < cap);
        previous = next;
    }
    uint8_t readOnly[sizeof(kEvo4)];
    for (unsigned i = 0; i < sizeof(kEvo4); ++i) readOnly[i] = kEvo4[i];
    for (unsigned i = 0; i < sizeof(kEvo4); i += readOnly[i]) {
        if (readOnly[i] == 26 && readOnly[i + 1] == 0x24 && readOnly[i + 3] == 10) {
            readOnly[i + 9] = 4; // channel 1 is readable, not writeable
            break;
        }
    }
    Uac2Playback ro{};
    assert(Uac2ParsePlayback(readOnly, sizeof(readOnly), 16, ro));
    assert(ro.featureVolumeMask == 0x1e && ro.featureVolumeWriteMask == 0x1c);
    assert(Uac2StereoVolumeChannels(ro.featureVolumeWriteMask) == 0);
    assert(p.channels == 4 && p.subslot == 2 && p.bits == 16);
    assert(p.dataEp == 0x01 && p.dataMaxPacket == 104 && p.dataInterval == 1);
    assert(p.feedbackEp == 0x81 && p.feedbackMaxPacket == 4 && p.feedbackInterval == 4);
    Uac2Playback p24{};
    assert(Uac2ParsePlayback(kEvo4, sizeof(kEvo4), 24, p24) && p24.alternate == 1 && p24.subslot == 4 && p24.dataMaxPacket == 208);
    Uac2Playback none{};
    assert(!Uac2ParsePlayback(kEvo4, sizeof(kEvo4), 32, none));
    assert(!Uac2ParsePlayback(kEvo4, 100, 16, none)); // truncated: no streaming interface
    // Capture (interface 2) and DFU (interface 3) never match playback.
    assert(p.streamInterface != 2 && p.streamInterface != 3);

    // Pacing: 48 kHz at 8000 microframes/s is exactly 6 frames.
    Uac2FeedbackPacer pacer;
    pacer.Start(48000, 8000, 104 / 8);
    assert(pacer.nominal == 6u << 16);
    for (int i = 0; i < 100; ++i) assert(pacer.Next() == 6);
    // 44.1 kHz: 5.5125 frames; over 8000 packets exactly 44100 frames.
    pacer.Start(44100, 8000, 13);
    uint32_t total = 0;
    for (int i = 0; i < 8000; ++i) { const uint32_t n = pacer.Next(); assert(n == 5 || n == 6); total += n; }
    assert(total == 44100);
    // Feedback: device 0.1 % fast, in 16.16; then 10.14-justified and garbage.
    pacer.Start(48000, 8000, 13);
    const uint32_t fast = (6u << 16) + 393;
    assert(pacer.Feed(fast, 4) && pacer.current == fast);
    total = 0; for (int i = 0; i < 8000; ++i) total += pacer.Next();
    assert(total >= 48047 && total <= 48048);
    assert(pacer.Feed((6u << 14) + 10, 4) && pacer.current == (6u << 16) + 40); // 10.14 -> <<2
    assert(!pacer.Feed(0, 4) && !pacer.Feed(0x7fffffff, 4) && pacer.current == (6u << 16) + 40);
    assert(pacer.Feed(6u << 14, 3) && pacer.current == 6u << 16); // full-speed 3-byte 10.14
    pacer.Start(48000, 8000, 5); assert(pacer.Next() == 5); // clamped to max packet

    // Isochronous TRB and endpoint context words.
    assert(XhciIsochControl(true, true, true) == (1u | 4u | 32u | (5u << 10) | (1u << 31)));
    assert(XhciIsochControl(false, false, false, 0x123) == (4u | (5u << 10) | (0x123u << 20)));
    assert(XhciIsochStatus(48) == 48);
    const auto out = XhciIsochContext(false, 1, 104, 48);
    assert(out.dw0 == 0 && out.dw1 == ((1u << 3) | (104u << 16)) && out.dw4 == (48u | (104u << 16)));
    const auto fb = XhciIsochContext(true, 4, 4, 4);
    assert(fb.dw0 == (3u << 16) && fb.dw1 == ((5u << 3) | (4u << 16)) && fb.dw4 == (4u | (4u << 16)));
    const auto mult = XhciIsochContext(false, 1, 0x1000 | 512, 512);
    assert(((mult.dw1 >> 8) & 3) == 2 && (mult.dw4 >> 16) == 1536);

    // Volume clamp in 1/256 dB.
    assert(Uac2VolumeQ8(-40, int16_t(0x8100), 0) == int16_t(-10240));
    assert(Uac2VolumeQ8(-200, int16_t(0x8100), 0) == int16_t(0x8100));
    assert(Uac2VolumeQ8(10, int16_t(0x8100), 0) == 0);

    // Sine: quarter points and accuracy against a few reference values.
    assert(Uac2SineQ15(0) == 0 && Uac2SineQ15(0x80000000u) == 0);
    assert(Uac2SineQ15(0x40000000u) >= 32700 && Uac2SineQ15(0xC0000000u) <= -32700);
    const int32_t s30 = Uac2SineQ15(0x15555555u); // 30 degrees: 16384
    assert(s30 > 16384 - 100 && s30 < 16384 + 100);
    // Tone: 1 s of 440 Hz at 48 kHz with 10 ms fades, peak within amplitude.
    Uac2Tone tone; tone.Start(440, 48000, 48000, 480, 8192);
    int16_t first = tone.NextSample(); assert(first == 0);
    int peak = 0, crossings = 0; int16_t prev = first; uint32_t n = 1;
    while (tone.Active()) { const int16_t v = tone.NextSample(); ++n; if ((v < 0) != (prev < 0)) ++crossings; prev = v; if (v > peak) peak = v; if (-v > peak) peak = -v; }
    assert(n == 48000 && peak <= 8192 && peak > 8100 && prev == 0);
    assert(crossings >= 878 && crossings <= 882); // 440 cycles, two crossings each
    assert(tone.NextSample() == 0);
    std::puts("usb uac2: PASS");
}
