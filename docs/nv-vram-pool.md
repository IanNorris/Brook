# RTX 2080 VRAM pool

The old render heap started at 5 GiB. With the desktop's RM client ceiling
of `0x1f3f70000`, that gave BOs 2,879.4375 MiB. NVIF independently
advertised the entire client span. On the same RM map the new allocator
admits 7,221.4375 MiB of BO capacity with the stock BAR configuration.
The largest initial free extent is 3,840 MiB. These values come from the
captured RM map in the host fixture.

| Range or owner | Capacity and placement |
| --- | --- |
| Low firmware and display | RM reserves the first 31.5 MiB. Brook keeps ordinary BOs above 256 MiB to cover the display rings, instance memory and BAR aliases. |
| RM, GSP and firmware at the top | All non-client FB regions are excluded. On the captured RTX card, this includes `[0x1f3f70000, 0x200000000)`, RM's BAR directory ranges, and its top firmware carve-out. |
| BAR1 client page tables | 1 MiB at `[0x10ff00000, 0x110000000)`. |
| P5 control diagnostic | 1 MiB at 4 GiB. The optional M3 copy diagnostic reserves its 64 MiB scratch from the pool on demand and holds it until reboot. |
| Persistent engines | An 8 MiB CE arena and 512 MiB GR arena, claimed at a high aligned address from the same RM-derived pool. GR retains its previous capacity and checked table ownership rules. |
| NVK and Glass | The remaining extents, with 64 KiB allocation granularity and optional 2 MiB alignment. Glass can present from below 4 GiB after validating the rounded CE mapping against the client FB region and pinning the exact source BO. |

The driver admits each usable FB region separately and refuses an
overlapping or out-of-bounds RM map. It uses the reported region table to
exclude firmware and RM-owned space. Optional static BAR qualification
adds a separate 48 MiB heap inside the low aperture. With the fault
aperture enabled and qualified, the pool reserves 1 GiB for BAR-backed
BOs and reports about 6,197 MiB ordinary plus 1,024 MiB BAR. These heaps
have distinct placement constraints and unallocated capacity.

NVIF `ram_user` holds the ordinary BO capacity, and
`NOUVEAU_GETPARAM_VRAM_USED` reports its occupied bytes. A separate
query reports BAR availability. The opt-in NVK ICD in
[mesa-nvk-pages-pkg](../tools/mesa-nvk-pages-pkg/README.md) recognizes
successful zero usage and uses live availability for both heaps.
Stock NVK reports the corrected sizes, but can retain its static
budget estimate if it opens while the ordinary heap is empty. Its
BAR budget is always a static estimate. NVK adds a budget allowance
and reports Vulkan-device usage separately from kernel-resident bytes.

The new allocator does not add BO migration. Under pressure, a request
allowing both domains can fall back to GART. A strict VRAM request can
return ENOMEM when there is no sufficiently large aligned extent, even
with free VRAM in smaller extents. Apps and their allocators can free
resources or retry with another memory type. The existing ordinary
VRAM BO path does not scrub backing on reuse.

## Desktop trial

1. Build a vgla4 desktop set from the branch with its existing
   `--nv-display --nv-gsp --nv-drm` and Glass settings. Keep the stock
   ICD and omit page-size and BAR experiments for the first comparison.
   Preserve the original profile, display resolution, and game settings.
2. After boot and at the BG3 menu, save `bridge hardware nv-gsp vm heap`.
   Check for about 7,221 MiB general capacity and sane free and largest
   extents. It reports ordinary and BAR heaps, GART, allocator failures,
   VAS slot failures and up to 12 allocation-owner rows. Use
   `nv-gsp vm heap 12` for the next page. An owner row is a DRM file's
   charges associated with its opening PID. Imported buffers are charged
   once to their original owner. Allocator totals include granule padding
   and backing still pinned outside a BO handle.
3. Record time to menu, presents per second, long GPU waits, general and
   GART usage, `nv-drm: ENOMEM` and `nv-drm: VM_INIT ENOMEM` counts.
   The old `ioctl nr 0x50 size 16 -> -12` line is VM_INIT, so it cannot
   establish BO allocation pressure. GEM_NEW is ioctl number 0x80. A
   GART allocation alone also cannot establish that an allocation spilled.
4. Repeat with the optional ICD and `NVK_BROOK_LARGE_VA=0` to qualify
   budget reporting without changing the leaf-size experiment. Compare
   `vulkaninfo` heap sizes and budgets with logged capacity and recent
   allocator snapshots. Run a VRAM pressure probe separately from the
   matched game measurement. Record which requests fail, fall back,
   and release capacity when the process exits.

## Dual-head latch repair trial

The first pool trial reached the BG3 menu in 393 s, with 3,261 MiB in VRAM,
458 MiB in GART and zero allocation or VAS-slot failures. Both heads
stopped flipping during the load, so the frame-rate result is unusable.

Code 3 is Brook's flip watchdog. The TU104 register sample `2c040100`
shows an idle window update and method executor. The exception register
`80` names C57E method `UPDATE` with reason zero. Both exception interrupt
masks were clear and GET, ARM offset and ARM handle matched the submission.
The offsets still point into the reserved display area below 256 MiB.
[TU104 registers](https://github.com/NVIDIA/open-gpu-doc/blob/master/manuals/turing/tu104/dev_display_withoffset.ref.txt#L482-L554) ·
[Exception register](https://github.com/NVIDIA/open-gpu-doc/blob/master/manuals/turing/tu104/dev_display_withoffset.ref.txt#L765-L787) ·
[C57E window methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/display/clc57e.h#L44-L49)

A late poll can first observe the committed ARM state after the submission
deadline, then fail before observing any later LOADV. The watchdog now
allows one two-frame observation window for a matching update after a late
confirmation or polling gap. The previous front buffer stays owned until
the latch is confirmed. Persistent stalls and actual exceptions still
take the usual fallback.

Repeat the exact stock-ICD, no-blur trial with both heads. Capture
`flip-latch-grace`, `flip-failed`, output removal and Glass fallback lines,
plus per-head present counters before BG3 and at the menu. Measure presents/s
only after both heads continue flipping. The retry should report the same
general VRAM capacity of 7,221 MiB.

### Glass under BG3 load

The latch repair kept both heads up on hardware. Glass later abandoned its
renderer after repeated `nv_present` EAGAINs. This return can occur after
the Vulkan fence completes, while the presenter waits for the shared nv-aux
lock, the previous copy, or an available scanout slot. It does not identify
the upstream bottleneck by itself. The retry build reports `stats_glass_retry`
with per-head `aux_busy`, `ce_busy` and `slot_busy` counts (lifetime totals;
the `window` object holds the same counts since the last `stats reset`).

Glass retries the already rendered image with backoff, then drops that
attempt and continues watching the desktop if the handoff is still busy.
A recent complete frame can retain its per-head lease for up to two seconds
after the last successful present, while the renderer is still retrying.
A lease that has expired or been released can only be reacquired with a
successful present. Hard errors and unverified copy completion still use the
existing fallback and quarantine paths.

`0x709ff4` is a dword access 0x9ff4 bytes into the movable PRAMIN BAR0 window.
The selected window base determines the backing VRAM address. Brook uses
PRAMIN for GPU page tables and context structures, including render-driver
operations that hold nv-aux. A single slow sample with no operation label
cannot distinguish those accesses or prove that the delay came from a game
job. The new log labels slow reads recorded under the render driver's lock.
[TU104 PRAMIN definition](https://github.com/NVIDIA/open-gpu-doc/blob/master/manuals/turing/tu104/dev_ram.ref.txt)

The optional `--nv-glass-priority` trial flag requests one explicit GR
timeslice group per authenticated Glass channel, HIGH interleave, and a
2,000 µs slice. If RM refuses setup and the unscheduled objects can be freed,
Glass opens the ordinary channel. If RM cannot attest cleanup, Brook keeps
the affected resources out of reuse. The trial keeps the existing global
runlist policy and graphics/compute preemption mode. An accepted RM request
does not guarantee that a long game dispatch can be preempted mid-job.
[NVIDIA RM group controls](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/common/sdk/nvidia/inc/ctrl/ctrla06c.h)

Use `--nv-glass-priority` with the existing stock-NVK, no-blur trial flags.
Save the `Glass priority` and channel scheduling lines at boot, the
`DESKTOP_NV_GLASS_PRESENT_BACKPRESSURE` and `DESKTOP_NV_GLASS_PRESENT_RESUMED`
lines, `nv-disp driver desktop stats` before and after the load, and
`nv-gsp vm heap` at the menu. Check that Glass remains attached, both heads'
Glass present counters advance, and actual windows appear in captures.
For a matched scheduling control, rebuild with only
`--nv-glass-priority` omitted. Compare the retry counters, GPU fence time,
and BG3 presents/s in the same scene.

### Crash diagnostics

The next set adds fatal-signal delivery logging, futex error reporting to
the kernel ring and per-thread syscall diagnostics. Follow the kernel log
from launch and keep `FAULT_SIG`, `FAULT_SIG_IMAGE` and `[futexerr]` lines with the last
heap and display snapshots. For a hang, capture thread comm, current
syscalls and a per-thread syscall histogram. Leave tracing off for the
timed control. [Fault signal logging](fault-signal-logging.md) ·
[Thread diagnostics](thread-diagnostics.md)

On the captured RM map, the fixed 1 MiB P5 reservation starts at 4 GiB.
The allocator requires each ordinary BO to fit inside one admitted extent,
so a BO cannot span that reservation or join separate firmware regions.
The earlier 2.9 GiB pool already placed ordinary BOs above 5 GiB. The new
pool also admits lower VRAM and moves the arena reservations upward.
The host tests cover allocation beside the hole, GEM to PRIME to VM_BIND
above 4 GiB, and CE crops from a source above 4 GiB into the low scanout rings.
Actual per-BO placement and the cause of the BG3 crashes still need hardware
evidence.

### Lock contention in the confirmed Glass trial

On `0dfe61ff`, RM accepted both high-interleave channels, the two heads
stayed on, and all 16 backpressure episodes recovered. The BG3 menu reached
11.2–12.1 presents/s per head, versus 5.6–5.7 on vgla2w.

The three `stats_glass_retry` counters are lifetime totals. A display stats
reset starts a new presentation and CE interval but leaves retry totals in
place. Snapshot the totals before and after a workload on the same boot.
In the captured run `aux_busy` changed from 15/16 at idle to 1,411/1,497
at the first menu sample, then to 1,421/1,507 at the second. Only ten
additional misses per head accrued over the roughly 33 s menu window.
CE and slot retry counters remained zero. Successful CE waits averaged
2.7–3.3 ms per frame per head.

The two slow PRAMIN samples were both attributed to `VM_BIND map`.
This identifies one load-time lock holder. The count of failed try-locks
does not measure total hold time or identify every holder. Measure the
load phase separately from steady menu pacing. At the menu, the renderer
reported roughly 20–27 ms of fence wait and 11–14 ms of GPU upload per
frame in the later samples. The present retries alone do not explain the
83–89 ms cadence.

The host bridge parser preserves the leading JSON object's fields and
adds the remaining objects in wire order under `records`. The display
stats reply now includes both heads and each companion record.
