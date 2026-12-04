#include "nv_glass_vblank_control.h"
#include "nv-vblank-clock.h"

#include <cassert>
#include <cstddef>

using brook::NvGlassVblankControl;

static_assert(sizeof(BrookGpuNvVblankPhase) == 24);
static_assert(offsetof(BrookGpuNvVblankPhase, periodUs) == 16);
static_assert(sizeof(BrookGpuNvVblankClock) == 56);
static_assert(offsetof(BrookGpuNvVblankClock, phase) == 32);

static void test_matching_pair()
{
    NvGlassVblankControl kernel;
    nv_vblank_clock client{};
    assert(!kernel.Requested(false) && kernel.Requested(true));
    assert(kernel.Pin(7) && !kernel.Pin(9));
    kernel.Provider(true);
    const uint64_t provider = kernel.provider;
    const uint64_t display = 19;

    // Off clears any exact phase before its independently scheduled tick is acknowledged.
    nv_clock_probe_result(&client, 0);
    const BrookGpuNvVblankClock off{0, provider, display, BROOK_GPU_NV_VBLANK_CLOCK_OFF, 0, {}};
    kernel.Offer(off, true);
    assert(!nv_clock_sample(&client, &off, 1000000, 1000100));
    assert(nv_clock_ack_pending(&client) && !client.glass_deadline_us);
    assert(client.poll_after_us == 1100100);
    assert(!kernel.Acknowledge(client.current, 9, display, false, 1000100));
    assert(!kernel.Acknowledge(client.current, 7, display + 1, false, 1000100));
    assert(kernel.Acknowledge(client.current, 7, display, false, 1000100));

    kernel.Set(true, false);
    kernel.Set(true, false);
    assert(kernel.epoch == 1 && !kernel.acknowledged);
    assert(!kernel.Acknowledge(off, 7, display, false, 1000100));
    BrookGpuNvVblankClock on{1, provider, display, BROOK_GPU_NV_VBLANK_CLOCK_READY, 0,
                            {1110000, 1094400, 16000, 0}};
    kernel.Offer(on, false);
    assert(!kernel.Acknowledge(on, 7, display, false, 1110200));
    kernel.Offer(on, true);
    auto tampered = on;
    ++tampered.phase.phaseUs;
    assert(!kernel.Acknowledge(tampered, 7, display, false, 1110200));
    assert(!kernel.Acknowledge(on, 7, display, false, 1360001));

    // A newly measured blank 300 us ahead is too close to the tick that just fired.
    assert(nv_clock_sample(&client, &on, 1110100, 1110200) == 17);
    assert(client.glass_deadline_us == 1126400 && client.glass && nv_clock_ack_pending(&client));
    assert(kernel.Acknowledge(client.current, 7, display, false, 1110200));
    client.acknowledged = 1;
    assert(!nv_clock_ack_pending(&client));

    auto busy = on;
    busy.state = BROOK_GPU_NV_VBLANK_CLOCK_BUSY;
    busy.phase = {};
    kernel.Offer(busy, true);
    assert(kernel.acknowledged && kernel.Fresh(1126500));
    assert(nv_clock_sample(&client, &busy, 1126500, 1126600) == 16);
    assert(client.glass_deadline_us == 1142400 && !nv_clock_ack_pending(&client));
    assert(!nv_clock_sample(&client, &busy, 1360000, 1360001));
    assert(!client.glass_deadline_us && !client.glass && !kernel.Fresh(1360001));

    // On -> Off -> On between polls never reuses an old receipt or measured phase.
    kernel.Set(false, false);
    kernel.Set(true, false);
    assert(kernel.epoch == 3);
    assert(!kernel.Acknowledge(on, 7, display, false, 1110200));
    kernel.Provider(false);
    kernel.Provider(true);
    assert(kernel.provider != provider);
    on.epoch = kernel.epoch;
    on.provider = kernel.provider;
    kernel.Offer(on, true);
    kernel.Revoke(9);
    assert(kernel.consumer == 7);
    kernel.Revoke(7);
    assert(kernel.Pin(8));
    assert(!kernel.Acknowledge(on, 7, display, false, 1110200));
    assert(!kernel.Acknowledge(on, 8, display, false, 1110200));
}

static void test_fallback_and_transition()
{
    nv_vblank_clock client{};
    nv_clock_probe_result(&client, EINVAL);
    assert(client.abi == NV_CLOCK_LEGACY);
    client = {};
    nv_clock_probe_result(&client, ENOSYS);
    assert(client.abi == NV_CLOCK_UNSUPPORTED && !nv_clock_ack_pending(&client));
    client = {};
    nv_clock_probe_result(&client, ENODEV);
    assert(client.abi == NV_CLOCK_UNSUPPORTED);
    constexpr int taggedResults[] = {EFAULT, EAGAIN, 0};
    for (const int error : taggedResults) {
        client = {};
        nv_clock_probe_result(&client, error);
        nv_clock_probe_result(&client, EINVAL);
        assert(client.abi == NV_CLOCK_TAGGED);
        nv_clock_failed_sample(&client, 1000000);
        assert(!client.glass_deadline_us && !nv_clock_ack_pending(&client));
    }

    uint64_t deadline = 1030000;
    assert(nv_clock_free_run_ms(&deadline, 1040000, 1040400, 16667, true) == 17);
    assert(deadline == 1056667);
    assert(nv_clock_free_run_ms(&deadline, 1057000, 1057300, 16667, false) == 17);
    assert(deadline == 1073334);
    // Expensive callback misses slots. Advance onto one future cadence boundary.
    assert(nv_clock_free_run_ms(&deadline, 1074000, 1135000, 16667, false) == 6);
    assert(deadline == 1140002);

    // A busy snapshot from a different display/provider invalidates even a fresh phase.
    client = {};
    nv_clock_probe_result(&client, 0);
    const BrookGpuNvVblankClock ready{7, 8, 9, BROOK_GPU_NV_VBLANK_CLOCK_READY, 0,
                                     {1000000, 990000, 16000, 0}};
    assert(nv_clock_sample(&client, &ready, 1000000, 1000100));
    auto busy = ready;
    busy.provider++;
    busy.state = BROOK_GPU_NV_VBLANK_CLOCK_BUSY;
    busy.phase = {};
    assert(!nv_clock_sample(&client, &busy, 1016000, 1016100));
    assert(!client.glass_deadline_us && !nv_clock_ack_pending(&client));
    const BrookGpuNvVblankClock off{8, 9, 9, BROOK_GPU_NV_VBLANK_CLOCK_OFF, 0, {}};
    assert(!nv_clock_sample(&client, &off, 1032000, 1032100) && nv_clock_ack_pending(&client));
}

int main()
{
    test_matching_pair();
    test_fallback_and_transition();
}
