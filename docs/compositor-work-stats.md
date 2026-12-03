# Compositor work and waits

Task Manager shows recent per-frame compositor work and elapsed wait time
per second above the process list. It compares two snapshots from the same
renderer instance. A dash means the interval is unavailable or contained no
sample for that per-frame metric. GPU memory in the process list remains
available on the drivers that provide it.

The compositor publishes cumulative `count`, `sum_ns`, `min_ns` and `max_ns`
counters in `/tmp/brook-desktop-stats.json`. The schema stays
`brook-desktop-stats/1`. Compute interval rates from consecutive snapshots
with the same `pid` and `started_ns` and increasing `seq` and `monotonic_ns`.

| Key | Definition |
| --- | --- |
| `frame_work.cpu_thread` | Scheduled compositor-thread CPU time for completed frames. It includes preparation, recording, submit and retirement work, and subtracts charged CPU time inside explicit synchronous Vulkan fence waits, including time spent spinning there. |
| `frame_work.gpu_timestamp` | Elapsed GPU clock time between the compositor's own command-buffer start and end timestamp reports. A sample requires valid timestamps and producer fences already ready at submission. Covers the Glass quad, graphics, and compute paths on timestamp-capable queues. |
| `frame_work.app_gpu_execution` | `null`. Current per-process counters cover allocations or job submission and retirement. Measuring app execution requires attributed GPU execution intervals per engine and process, with overlapping intervals accounted for once. |
| `measured_waits.pacing_or_idle` | Elapsed wait at the display pacing and quiet-desktop poll sites. These sites can wake early for useful work. |
| `measured_waits.own_fence` | Elapsed time at Vulkan fence waits and in the async loop's fence-pending sleep. When a submission still depends on a client semaphore, the Vulkan fence wait can include that dependency. |
| `measured_waits.client_latch` | Elapsed poll time while the renderer was explicitly waiting for a producer latch. |
| `measured_waits.present_handoff` | Elapsed time in measured handoff attempts, slot waits and backpressure retries. The kernel call can perform work as well as wait. |

Wall waits are separate from frame work and should not be added to reconstruct
frame time. Handoff CPU work remains in the CPU figure because the syscall
does not expose its wait-versus-work breakdown. GPU timestamp spans can include
engine scheduling gaps, and do not measure hardware utilization or attribute
work on a parallel engine. Deferred and rejected frames have no per-frame
sample. A successful fullscreen copy can have a CPU sample and handoff time,
but GPU copy time is unavailable without copy-engine timestamps. Idle and
display waits occur outside the measured frame CPU intervals. The legacy
`glass_frame_time` wall-time diagnostics remain in the JSON.

## Attended RTX check

Use the renderer and Task Manager from the same build. Start Task Manager, let
its labels refresh twice, and preserve the JSON before and after each interval.

- **Idle desktop.** Leave both heads quiet for 15 seconds. Check the paced or
  idle wait rises even while the renderer skips unchanged frames. If the
  desktop presents regularly, verify the frame CPU and GPU fields do not
  mirror the roughly 16.7 ms refresh interval merely because pacing does.
- **Window drag.** Keep dragging a visible opaque window for 15 seconds.
  Check the composition CPU and GPU sample counts rise with measured presents.
  Compare counts, averages and wait buckets to the desktop idle interval.
- **BG3.** Capture 15 seconds in the same settled scene with fullscreen direct
  active and via composition. Cross-check present counts, measured GPU
  timestamp coverage and fence/handoff waits. An interval with no measurable
  composition should show a dash for GPU work. BG3's CPU remains visible in
  the process list, and per-process GPU time remains explicitly unavailable.
- **Regression gate.** Compare quiet-desktop CPU usage and game frame times
  with the previous renderer. Sample counts and wait totals quantify
  coverage. A hardware capture is needed to measure the added clock-read cost
  and validate timestamp coverage on the attended GPU.
