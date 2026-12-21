# NVK trial memory reporting

This optional package uses the repository's pinned Mesa 26.0.6 and adds
`brook-memory-budget.patch` alongside the existing large-VA patch. Stock
runtime graphics remain unchanged. The source audited for this change is
`/nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source`.

NVK reads its general VRAM heap size from NVIF `ram_user`. Physical
`ram_size` and GETPARAM `FB_SIZE` remain the card's physical capacity.
Brook publishes its general allocation pool through `ram_user` and the
separate CPU-visible pool through `bar_size`. Kernel-internal arenas are
excluded from those capacities before publication. General used/free
values include allocations retained after uncertain teardown.

Stock Mesa discovers GETPARAM_VRAM_USED support by testing whether usage
is nonzero. Its winsys also asserts that a successful query is nonzero.
The trial patch uses UINT64_MAX only for query failure, preserving truthful
zero usage. Successful support discovery remains valid on an empty heap.
A later query failure produces a conservative zero available estimate.

The optional private GETPARAM `0x42524f4f4b000001` returns free bytes in
Brook's separate BAR pool. Unsupported kernels return an ioctl error and
retain stock BAR budgeting. On support, NVK creates a separate BAR heap,
even when BAR capacity is at least general capacity, and queries its free
bytes independently. The kernel rejects inconsistent snapshots where free
BAR bytes exceed BAR capacity. The patch clamps the driver-side result to
the published BAR size.

For each heap, NVK keeps its existing budget formula

```
heapUsage  = this NVK physical-device object's requested-heap allocations
heapBudget = floor_MiB(0.9 * min(available + heapUsage, heapSize))
```

The existing process accounting excludes some driver-internal allocations
and counts an allocation against the requested Vulkan memory type even if
the kernel initially places it in GART. It is an estimate, not a physical
residency ledger. Multiple separately created Vulkan physical-device
objects do not become a single kernel process account.

Stock NVK with corrected Brook GETPARAM sees changing general availability
when support is discovered with nonzero initial usage. Its BAR budget
remains static and empty initial usage disables dynamic general reporting.
The opt-in trial ICD closes those two reporting gaps. The existing 90%
rounding can return a zero budget under extreme pressure, including a
sub-MiB BAR budget. This patch does not change that upstream formula.

Brook's BO policy tries VRAM and then GART for an allocation requesting
both domains, except CPU-visible allocations remain in their admitted
visible pool. It has no live eviction/migration engine. A resident BO does
not move merely because its budget changes. If general allocation cannot
find the required extent and fallback is permitted, new BOs can start in
GART. Fragmentation and contiguous system-page allocation can still cause
ENOMEM below a byte budget. Host tests verify these allocation decisions.

The live `nv-gsp vm heap` diagnostic separates global allocator residency
from BO-owner charges. Original-owner PID and file identity survive PRIME
export, cross-file imports and owner close while references remain. Imports
do not double charge. Failed checked teardown retains the original charge
and marks it quarantined. Per-owner BO bytes use GEM sizes. Global allocator
usage additionally includes granule rounding, VMA-only retained backing and
internal leases. Cumulative backing allocation failures survive owner exit.
Structured rows are paged, with total count and a distinct owner identity
for each render file opened by a PID.

## Optional compression gate

`--arg compression true` adds `brook-compression.patch` through a separate
override, so the main patch list is unchanged. NVK 26.0.6 enables Turing
colour/Z compression only for nouveau uAPI 1.4.2 or later; Brook reports
1.4.0 because 1.4.1 also enables NVK's transfer queue. The patch also
accepts the private GETPARAM `0x42524f4f4b000002`, which a Brook kernel
answers with 1 only when `nv-drm-compression` was admitted. Linux and older
Brook kernels reject the parameter, leaving the stock gate. Setting
`NVK_BROOK_NO_COMPRESSION=1` turns compression off for one process, for A/B
runs on the same ICD.

The RTX shipped this build as its Steam ICD in T30 only; from T31 it is
opt-in (`nix/rtx-nvk-compress-icd.nix`, see `docs/nv-vm-pages.md`). NVK only
compresses images bound to their own dedicated allocation; suballocated
images keep the uncompressed kinds.

## Verification

`test_nv_memory_accounting` exercises truthful zero queries, unsupported
queries, allocation granules, closed-but-mapped handles, export/import
ownership, detached owners, teardown quarantine, copyout rollback,
ENOMEM accounting and VRAM-to-GART initial placement. It runs with the
existing DRM-core host tests and never opens a render node.

The source fixture applies the actual patch to the pinned Mesa source,
extracts its winsys query and NVK budget functions, compiles them, and runs
deterministic ioctl fixtures for zero, failure, split-pool pressure,
clamping and the stock BAR fallback. It validates the calculation and query
contract independently of a device.

```sh
python3 tools/mesa-nvk-pages-pkg/test-memory-budget.py \
  /nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source
nix-build tools/mesa-nvk-pages-pkg --cores 4 --max-jobs 1 --no-out-link
```

Physical acceptance still requires comparing Vulkan memory properties and
budget samples with `nv-gsp vm heap` while allocating and releasing known
general and BAR buffers. A controlled producer/export/import sequence
should retain usage until the final reference. This build and its host
fixtures do not establish physical allocation success or game performance.

## BG3 constant-buffer A/B

Use this same trial ICD for both runs with identical graphics settings and
`NVK_BROOK_LARGE_VA=1` on the 2 MiB kernel trial. Start a fresh BG3 process
for each run. Use `NVK_BROOK_NO_BINDLESS_CBUF=0` for the control and
`NVK_BROOK_NO_BINDLESS_CBUF=1` for the experiment. The switch defaults to
off and participates in NVK's shader and pipeline cache identity. Warm
each mode's cache before measuring the same scene.

In the experimental mode, NVK stops promoting descriptor-backed UBO
loads to indirect constant-buffer binds. It reads these descriptors
from the shader in the ordinary address format. This preserves late
descriptor updates and removes the synchronous MME fetch. Bindings whose
address NVK already knows during command recording, such as dynamic UBO
bindings, can still be emitted directly. Switching the descriptor format
alone would leave the Turing MME's synchronous read in place.

Compare long GPU jobs per frame, frame pacing and presents/s. Capture a
short EXEC sample with each mode to verify the indirect binds disappear
and compare total graphics work.

## BG3 mappable-VRAM A/B

`NVK_BROOK_MAPPABLE_VRAM` controls the discrete GPU's
`DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` type. The private visible-free
GETPARAM distinguishes Brook's BAR capacity report from other kernels'
reports. A successful query returning zero free bytes still identifies the
capability.

| Mode | Brook with BAR size zero | Brook with a nonzero BAR size |
| --- | --- | --- |
| `auto` (default) | VRAM and system heaps, two types | Separate BAR heap, three types |
| `on` | Two heaps, three types, with the mappable type on VRAM | Separate BAR heap, three types |
| `off` | VRAM and system heaps, two types | VRAM and system heaps, two types |

With an unsupported private query, `auto` preserves stock classification.
Tegra keeps its two device-local system-memory types. The fixture above
compiles and tests the patched heap and type initialization, including
BAR capacity equal to VRAM, an exhausted BAR pool, and pre-Maxwell GPUs.

The pinned Mesa source builds buffer, image and generated-command type
masks from `mem_type_count`. Image and imported-memory restrictions filter
by flags. Device allocation resolves the selected type index into that
type's heap and flags. The memory budget enumerates the heaps that were
created. Common WSI iterates `memoryTypeCount` and filters each candidate
by its flags. The system type moves from index 2 to 1 and the system heap
moves from index 2 to 1 only when a separate BAR heap was present.

This flag changes Vulkan's public types. NVK's direct allocations still
reach Nouveau's kernel memory interface:

- The sampled-image and sampler descriptor tables, host-updated descriptor
  sets, event heap, zero page, mapped command-pool BOs and indirect execution
  sets request local mappable allocations. Brook's legacy BAR-zero policy
  can still place them in GART. Relevant source includes
  `nvk_descriptor_table.c:71–73`, `nvk_descriptor_set.c:741–744`,
  `nvk_device.c:179–181,252–255`, `nvk_cmd_pool.c:24–30` and
  `nvk_indirect_execution_set.c:311–313`.
- The queue push stream, upload staging stream and query results request
  GART explicitly, in `nvk_mem_stream.c:32–35` and `nvk_query_pool.c:109–113`.
  The shader heap uses CPU mappings only with a fully visible BAR and
  otherwise uses the upload path (`nvk_device.c:242–248`). The legacy QMD
  heap is mappable on pre-Maxwell-B devices (`nvk_device.c:259–264`).

For the int29o daily A/B, extract the bundle under `/data/home/aq-mvram`,
verify `SHA256SUMS`, and set `VK_DRIVER_FILES` to that folder's
`nouveau_icd.x86_64.json`. Hold `NVK_BROOK_LARGE_VA`,
`NVK_BROOK_NO_BINDLESS_CBUF`, graphics settings and the scene fixed.

1. Start a fresh BG3 process with `NVK_BROOK_MAPPABLE_VRAM=on`. Measure frame rate and take an EXEC capture in the same scene.
2. Repeat with `NVK_BROOK_MAPPABLE_VRAM=off`. Compare vertex and constant residency and frame rate, or record the Vulkan error if the application requires the removed type.

## Synchronisation A/B switches (`nvk-sync-ab.patch`, 2 Dec)

Five more trial switches, all off by default, for the BG3 barrier analysis
(`notes/render/nvk-barrier-analysis-2dec.md`). The active set is printed
once to stderr as `nvk-brook: sync-ab ...`.

| switch | effect | where |
|---|---|---|
| `NVK_BROOK_SYNC_STAMPS=1` | GPU timestamps before and after each pipeline barrier, `vkCmdWaitEvents`, CE copy, META copy, render pass and command buffer; one JSON line per executed CB | `nvk_brook_sync.c`, `nvk_brook_stamp_ring.c` |
| `NVK_BROOK_META_COPY=1` | same-format colour `vkCmdCopyImage` of at least `NVK_BROOK_META_COPY_MIN_KIB` (256) on a graphics queue is drawn by 3D (vk_meta blit, nearest, raw UINT views) instead of the copy engine | `nvk_cmd_meta.c:nvk_brook_meta_copy_image` |
| `NVK_BROOK_EVENT_NOSWITCH=1` | `vkCmdWaitEvents` acquires with `ACQUIRE_SWITCH_DISABLED`; `=2` also replaces the acquire by a plain barrier when every event was set earlier in the same CB | `nvk_event.c:nvk_CmdWaitEvents2` |
| `NVK_BROOK_NO_BARRIER_WFI=1` | diagnostic upper bound: pipeline barriers emit no `WAIT_FOR_IDLE`/CE non-pipelined drain; storage-write flushes become `INVALIDATE_SHADER_CACHES_NO_WFI`. Rendering may break. | `nvk_cmd_buffer.c:nvk_cmd_flush_wait_dep` |
| `NVK_BROOK_ATT_NOWFI=1` | no drain for barriers whose source and destination are only attachment stages/accesses, with no layout change or ownership transfer | `nvk_cmd_buffer.c:nvk_cmd_flush_wait_dep`, `nvk_brook_sync.c:nvk_brook_attachment_only_barrier` |

### Stamps

Each stamp is a four-word semaphore release (payload + 64-bit ns timestamp)
on the subchannel in use: 3D `SET_REPORT_SEMAPHORE` (pipeline location NONE
for openers and barrier/event closers, ALL for render-pass and CB ends),
compute `SET_REPORT_SEMAPHORE` (after preceding compute work), or a CE
four-word semaphore for copies. Recording writes a dummy address. At submit
`nvk_queue_submit_exec` patches the semaphore address and a unique token into
the push buffer, pointing at a per-queue 1 MiB GART ring
(`NVK_BROOK_SYNC_STAMPS_SLOTS`, default 65536). A record is complete when all
its tokens have landed. Secondary and `SIMULTANEOUS_USE` command buffers are
not stamped.

The log goes to `$NVK_BROOK_SYNC_STAMPS_OUT` (default
`/tmp/nvk-sync-<pid>.log`). It is flushed at every `vkQueuePresentKHR` and
every `NVK_BROOK_SYNC_STAMPS_EVERY` (256) submits, with a final line per
queue at device destroy. Lines:

```
{"q":"0.0","f":12,"cb":3,"sub":456,"t0":<ns>,"ev":[["bar",2,10.123,4.200,"3d"],["rp",3,14.5,812.0,"3d"],...,["cb",0,0.0,2400.1,"3d"]]}
{"present":13,"cpu_ns":...,"result":0}
```

Each `ev` entry is `[label, pass, start_us, dt_us, engine]`, with start
relative to the CB's first stamp. `cb` is the CB ordinal since the last
present (+1 matches the Windows `cbN` numbering). Labels: `cb`, `bar`,
`wev`, `rp`, `ce_img`, `ce_buf`, `ce_b2i`, `ce_i2b`, `mcopy`.

`nvk-sync-stamps-summary.py LOG --windows .../Withers.cbsum.txt` prints the
per-CB medians next to the Windows per-CB times.

Tests: `python3 tools/mesa-nvk-pages-pkg/test-sync-stamps.py` compiles the
ring from the patch with ASan/UBSan and checks reservation, wrap, lap
detection, token completion and the JSON format. The barrier and META
paths need an NVK device; the build host's GM107 runs the proprietary
driver, and QEMU has no NVK path.

### Frame stamps (aq-h, 2 Dec)

`NVK_BROOK_FRAME_STAMPS=1` (implied by `NVK_BROOK_SYNC_STAMPS=1`) records the
present chain on CLOCK_MONOTONIC into the same log, so one bad frame can be
joined with the waylandd and Glass stamp logs (`tools/frame-stamps`):

| line `"w"` | where | fields |
|---|---|---|
| `swapchain` | X11 WSI, once per swapchain | actual and requested present mode, image count, min requested, explicit sync, Xwayland, size, dma-buf inode and pixmap per image |
| `mode_change` | X11 WSI | per-present mode switches (maintenance1) |
| `acq` | vkAcquireNextImage(2)KHR | entry `t0`, exit `t`, image, result, timeout |
| `acq_wait` | inside the X11 acquire | how long and on what: `pull` (implicit sync acquire queue, fed by IdleNotify), `release` (explicit sync release point), `shmfence` |
| `pres` | vkQueuePresentKHR | entry/exit, image, present id, device frame number |
| `submit` | vkQueueSubmit(2) | entry/exit, queue, submit and CB counts |
| `q_pull`, `q_fence` | WSI present thread | took the image; WaitForFences (mailbox on Xwayland) |
| `send` | WSI present thread | PresentPixmap: image, serial, target msc, options |
| `fifo_wait` | WSI present thread | FIFO wait for the previous serial's CompleteNotify |
| `complete` | WSI event thread | CompleteNotify arrival: serial, msc, ust, mode |
| `idle` | WSI event thread | IdleNotify arrival: image, serial |
| `cal` | helper thread | GPU timer vs CLOCK_MONOTONIC (`cpu0`, `gpu`, `cpu1`), best of three every flush; needs the Brook GETPARAM `0x42524f4f4b000003` (int30o kernel), else one `cal_unsupported` line |
| `stats` | helper thread, 1/s | ring written/dropped, helper time, probe cost per wrapper `[n, sum_ns, max_ns]` |

GPU CB lines (SYNC_STAMPS) gain `cpu_ns` (driver submit, CLOCK_MONOTONIC) and
`t1` (GPU time of the CB's last stamp).

The probe is buffered: writers claim a slot in a lock-free ring
(`src/vulkan/wsi/wsi_brook_trace.c`, `NVK_BROOK_FRAME_STAMPS_SLOTS`, default
65536) and a helper thread (`nvk-brook-stamp`) drains it every
`NVK_BROOK_FRAME_STAMPS_FLUSH_MS` (default 100), dumping completed GPU stamp
records and a calibration sample in the same pass, and at exit. The present
wrapper no longer dumps the queues before taking its CPU stamp;
`NVK_BROOK_SYNC_STAMPS_SYNC=1` restores that synchronous dump (and the
every-N-submits dump) for measuring the probe, with its cost in `probe_ns` and
`probe_sync_dump`. `test-frame-stamps.py` checks the ring under ASan/UBSan and
TSan (order, no loss, lap accounting, flusher removal) and prints the cost of
one stamp.

Layout for later GPU breadcrumbs (extensible on purpose):
- GPU stamp sites carry `nvk_brook_stamp_meta {label (type), engine, pass, pair, op}`;
  `label` is the type (add enum values to `nvk_brook_stamp_label` and names), `op` is the API
  op index (vkCmd* ordinal in the CB, 0 = not recorded) printed as an optional 6th element of an
  `ev` entry. Each CB line carries `"fmt":2` (`NVK_BROOK_STAMP_FORMAT`), `t0`/`t1` and `cpu_ns`.
  Each stamp is a 4-word semaphore release (payload + 64-bit GPU ns), so a WFI-bracketing pair is
  two sites with `pair` linking them.
- The CPU ring (`struct wsi_brook_ev`, 64 bytes) has a `kind` type field (`enum wsi_brook_ev_kind`,
  append new kinds before `WSI_BROOK_EV_COUNT` and a case in `wsi_brook_ev_print`), two
  CLOCK_MONOTONIC times (`t0`, `t`), an object handle (`sc`), two 64-bit payloads (`a`, `b`, e.g.
  a GPU timestamp and an op index) and three 32-bit ones (`img`, `res`, `c`).
- GPU timer domain: `cal` lines (cpu0, gpu, cpu1) every flush map GPU ns to CLOCK_MONOTONIC;
  `brook-frame-merge.py` (`GpuClock`) interpolates between samples.

### GPU breadcrumbs (aq-i)

Set `NVK_BROOK_BREADCRUMBS=1` to enable GPU breadcrumbs, aq-h's buffered
frame tracing, and GPU clock calibration. Keep the flag off for the baseline.
`NVK_BROOK_SYNC_STAMPS_OUT` selects the JSONL file. Breadcrumbs add:

- Host FIFO timestamp reports for barrier drains and SetEvent/WaitEvents.
  The reports disable release WFI. A barrier ends before destination
  invalidation. An event-wait measurement covers the acquire sequence
  (or the local barrier when `NVK_BROOK_EVENT_NOSWITCH=2`).
- Render-pass and copy timing inherited from aq-h, plus consecutive dispatch
  runs, blits, clears (including fills), resolves and buffer updates. GPU
  intervals across different engines can overlap. NVK's internal rendering
  for transfer commands can appear as nested render-pass intervals.
- `s_cb` (zero-based index within a submit), independent of the frame-relative
  `cb`. The sixth event array item is the closing `vkCmd*` ordinal, one-based
  in the recording. A seventh item gives the opening ordinal when it differs.
  Supported Vulkan aliases share an ordinal with their core entry point.
  Nested Mesa calls get the enclosing application's command ordinal.

The existing recorder traces primary command buffers recorded without
`SIMULTANEOUS_USE`. Missing or skipped command buffers leave holes in
`s_cb`. The ring can drop records under load. Timestamp reports also cost
GPU work, so compare the same scene with tracing on and off before comparing
timings across drivers.

```sh
python3 tools/mesa-nvk-pages-pkg/nvk-breadcrumbs-summary.py trace.jsonl \
  --frame FRAME --queue QUEUE --submit SUBMIT \
  --windows /data/Programming/Brook/notes/render/windows-nsight-bg3-tools/Withers.cbsum.txt
```

The report gives GPU elapsed time, barrier drain time, event wait/release
time, and time outside instrumented scopes per command buffer and render
pass. A positive inter-CB gap is the difference between adjacent recorded
timestamps. It can contain work outside the sampled scopes. The Windows
comparison is positional, using CB 2 for Brook index 0 by default. Use
`--windows-first-cb` when the submits start in different places and check
pass counts before interpreting ratios.
