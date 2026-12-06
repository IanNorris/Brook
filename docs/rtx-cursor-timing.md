# RTX cursor and desktop stall diagnostics

The diagnostic is off at every boot. Use a matched kernel and XHCI.MOD. Older
modules do not supply report or drain samples. No renderer or scheduler option
changes, and the capture does not record pointer coordinates or button, key,
window or file contents.

## Attended capture

1. Record the running boot ID, build and CPU count. Use the existing relay on
   that boot. Send `bridge hardware cursor timing on`, then confirm it returns
   a nonzero generation. Verify `cursor timing current N` obtains HID reports
   while the operator continuously moves the USB mouse back and forth. Keep the
   cursor visible and stay away from clamped desktop edges. Use real motion
   during every sample. An automated pointer injection is a negative control,
   and an idle mouse can legitimately stop producing USB reports.
2. Capture at least two complete 5 s windows for each of three arms where
   available: responsive desktop, Steam launch under naturally high device I/O,
   and any sluggish state after USB traffic has fallen. Keep the pointer and
   Settings resize gestures comparable. Collect
   `bridge hardware cursor timing previous N` for each CPU during the first
   seconds of a new window. Group by returned generation and window integer,
   and discard incomplete first or mixed-index reads. Use smaller CPU batches
   if relay latency exceeds the polling budget. `cursor timing pending` is a
   point-in-time witness while the operator is still moving.
3. Save the same bounded klog period and existing desktop/USB counters. Offline
   compare USB device bytes, `desktop-stall`, `desktop-backpressure`,
   `desktop-denial` and existing retry buckets. Relative monotonic timestamps
   can be paired with the diagnostic window start (`window * window_ns`).
   Avoid job or upload churn during the sample. Send `cursor timing off` after
   capture.

Each histogram is `[sample_count,p99_upper_bound_ns,max_ns]`. The ingress unit
is an interval between decoded successful pointer reports on the **same**
endpoint. The window/CPU records the second decode. IRQ and poll both drain the
same ring. Each `xhci` row is `[drains,events,storage_endpoint_events,max_batch]`
per controller on that CPU. These are dispatch batches and endpoint events,
including command/status endpoints for UAS, rather than wire timing or write
bytes. A rising `lifetime_drops` counter means a status reader collided with a
metric writer. A gap spanning a dropped sample is omitted.

Overlay data is taken only when authorized NVIDIA Glass obtains a visible
cursor snapshot. The oldest/newest ages describe the first/latest physical
motion coalesced into each copied snapshot. They are recorded on the renderer
caller's CPU. The source mask identifies HID CPUs of those delivered motions.
Unstamped movement invalidates the pending physical group. Hidden or failed
copies are counted separately and do not produce latency samples. Neither
these snapshots nor successful present handoffs establish the time pixels
appeared on a panel. A pending marker requires both an old undelivered motion
and a recent new motion. It has desktop-wide scope because cursor reads carry no
head index.

`desktop-stall` requires a single >500 ms completed present handoff or chrome
capture call. Present markers identify the head and frame epoch. Chrome
capture is desktop-wide and its token is the operation number. Continuous
refusals with no individual call over 500 ms still contribute to the existing
retry counters. Per-head `desktop-backpressure` records the exact no-candidate
state before any attempt to kick the Glass CE. Chrome `desktop-denial` identifies
an actual kernel owner-gate ENODEV without logging credentials. The legacy
`after_software_ce slot_busy detail=255` points only to the last gate passed
before Back returned no eligible slot. It does not establish that software CE
was active. For a numeric slot, a separate post-selection fence may block it.

## Sluggish resize isolation on the existing build

This portion needs no diagnostic kernel. Snapshot the verified waylandd and
VKRENDER thread groups at roughly 1 s intervals for one resize. Read only their
`/proc/PID/task/TID/stat` entries and `/proc/uptime`, keeping each PID, TID and
comm. Subtract fields 14 and 15 on TIDs present in both samples, parsing after
the final `)` so spaces in comm do not skew fields. Each tick is 10 ms. Divide
`(delta_utime + delta_stime) * 0.01` by measured elapsed seconds for each
thread's fraction of one CPU. Treat thread/group restarts as a new pass and
avoid adding group-stat totals to the per-thread sum. Where available compare
with a short existing runtime profiler trace for runnable-but-not-running and
blocked distinctions, which CPU deltas alone cannot establish.

Take concurrent snapshots of the existing `$XDG_RUNTIME_DIR/brook-waylandd-<display>.json`
(or `/tmp` if no runtime dir is configured), plus Glass stats and klog. Filter
the affected toplevel by `wm` in `surfaces[]`. Pair by configure serial using
`configure_history[]` and convert `ms_ago` against its snapshot `now_ms`.
The path is WM resize → configure sent → matching ACK → matching client
commit → Glass handoff. A prompt commit with a delayed handoff separates output
backpressure from a delayed configure or a slow client. If the status file
stops updating, the last receipt cannot say how far a new request progressed;
use the `WM_EVT_RESIZED`/ACK logs and profiler. Capture the first delayed
resize before repeating, since the configure history is bounded.

Sustained high writes are not required for the persistent sluggish state in
the owner capture. The recorded 0.7–1.2 s of retry time per 5 s is cumulative.
It cannot by itself show a continuous 5 s stall or establish which producer
held a display slot. Process write attribution is a separate instrument.
This kernel has no `/proc/PID/io`; the exported USB throughput counts
device transfers and does not identify their initiating task.
