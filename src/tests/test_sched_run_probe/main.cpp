#include <cassert>
#include "sched_run_probe.h"

int main()
{
    brook::SchedRunProbe probe{};
    probe.enabled = true;

    probe.Queue(100);
    probe.Queue(160); // Migration and re-selection preserve the first ready time.
    probe.Dispatch(200);
    assert(probe.sample.dispatches == 1 && probe.sample.max_runnable_ns == 100);

    probe.Queue(300);
    probe.Cancel(); // A blocked or stopped task cannot accumulate runnable time.
    probe.Queue(950);
    probe.Dispatch(1000);
    assert(probe.sample.dispatches == 2 && probe.sample.max_runnable_ns == 100);

    probe.Dispatch(1200); // An actual dispatch without an observed ready interval.
    assert(probe.sample.dispatches == 3 && !probe.readyAt);

    probe.Queue(1300);
    probe.Dispatch(1250);
    assert(probe.clockFailed && probe.sample.max_runnable_ns == 100);

    probe = {}; // START is a new run, and STOP clears any pending interval.
    assert(!probe.sample.dispatches && !probe.sample.max_runnable_ns && !probe.clockFailed);
    probe.Queue(0);
    assert(probe.clockFailed && !probe.readyAt);
}
