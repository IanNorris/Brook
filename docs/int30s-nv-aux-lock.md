# NVIDIA AUX/display lock in int30s

The overnight int30s render-thread profile put 1,749 of 1,758
`NvdChannelSubmit` leaf samples at the load in the shared ticket-lock wait.
The renderer, submitter, and some firmware control paths share this lock
because BAR0 PRAMIN has a device-global selection register.

## Frame-path changes

- Glass and fullscreen copy keep synchronous syscall semantics. The renderer
  still owns the source and the destination slot is reserved from successful
  kick until the ticket resolves. Semaphore probes use zero wait budget under
  the AUX lock. The gap between probes is outside the lock. Completion
  rechecks the live head, mode transition, slot mapping and ownership before
  publishing the flip. Uncertain DMA retains the existing quarantine.
- Legacy CE presents, deferred flips, layer retirement and the display poller
  use single probes. A legacy DMA ticket continues to retain its shadow and
  any layer backing until completion or quarantine. The layer can be replaced
  in its table while the preceding copy holds its own backing reference.
- A Glass screenshot reserves the sampled front while copying it. Its
  isolated readback channel probes with the same unlock/relock pattern and
  retains the existing 20 ms capture deadline. The CPU copy also runs outside
  the lock while the capture owns its source or the pinned staging buffer.
- CE teardown first closes admission and probes the existing requests with
  the lock dropped between attempts. A timed-out drain does not tear down the
  CE channel or continue to RM unload. Completion IRQ teardown and renderD130
  retraction follow the drain, before RM unload.

## Remaining holder audit

| Acquisition group | Operations covered | Wait/hold review |
| --- | --- | --- |
| Present, capture and poll | `PresentOutput`, `NvPrimaryPoll`, `NvGlassPresent`, `NvGlassReadFront`, layer retirement, CE stop | CE semaphore waits removed from the lock. Legacy software damage comparison, writes, verification, and `NvCaptureHole` still do bounded CPU work inside it. |
| Frame and modeset status | available/retained frame, vblank/flip log, ARM/fence, snapshots, underflow and IMP | Mostly state or MMIO snapshots. Fence polling and scanout dump already release before sleep. Some diagnostic rendering and formatting still run under the lock. |
| DP and display control | `NvAuxHandle`, DP boot watch, DP polling/retrain, presenter startup and shutdown, display RM verbs | AUX transfer and link-training routines still hold the lock while waiting for register transitions. Manual display bring-up and RM verbs may also wait. Removing these needs transaction ownership that survives dropping the lock. |
| Runtime GSP | event drain, optional telemetry RM, perf watch/hold/status/levels, fault dump/shadow, VAS and L2 operations | Event drain uses a bounded nonblocking receive, and timer sleep happens before acquiring. Optional firmware sampling and controls still issue RM RPCs while holding the lock. |
| GSP setup and diagnostics | P4 keep-display, P5, CE start, autostart, GR diagnostics, BAR1 retarget, PT shadow, VRAM dump, completion-route probe and IRQ arming | Boot and explicit maintenance can hold it through firmware/MMIO work. VRAM dump and completion sample waits are outside the lock between bounded snapshots. Some setup paths still contain waits or long CPU/PRAMIN sections. |
| Render submission and completion | `NvdChannelSubmit`, `NvdL2Flush`, completion vector/status reads | The submit lock still orders PRAMIN window selections and USERD publication before the doorbell. GART/FIFO cache flush and MMIO remain inside the submission. |

The frame-path change does not establish a universal no-waits invariant.
Keep the first RTX comparison attended and leave firmware diagnostics,
retraining and optional RM telemetry out of the measurement interval.

## RTX comparison

In both arms enable `bridge hardware nv-aux lock-stats on` for the same
short interval. Collect `bridge hardware nv-aux lock-stats` immediately
before and after, then switch recording off with `lock-stats off`. Count and
contention are cumulative. For interval p99/max compare fresh boots or
collect the records before any diagnostics are enabled. Each site reports
count, contended entries, exact max elapsed nanoseconds and a logarithmic
bucket upper bound for p99. Observed owner counts sample the published
acquisition site at contention. They can miss lock handoffs and do not
attribute a duration.

Use the Withers setup and pinned breadcrumbs from the existing fullscreen
plan, separating high-rate profiling from the timing intervals. Compare the
render thread’s ticket-loop share, the observed owner sites, and per-head
CE waits. Exercise screenshots, Alt-Tab, fullscreen entry/exit, a moving
sibling, and normal shutdown outside the timed interval. Watch for a stale
frame, refused slot, quarantine, failure to drain or render submit errors.
