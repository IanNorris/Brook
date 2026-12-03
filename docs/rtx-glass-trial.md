# RTX Glass trial

Glass runs as a boot service on both NVIDIA outputs when available. The
standard RTX profile uses the CPU compositor. For a one-head control, boot
with the primary monitor attached. For the dual-head trial, enable both
monitors and confirm that head 1 joins at x=3840 for two 3840×2160 panels.
Each head can return to software independently. A CE failure returns both
heads to software, with an uncertain destination excluded from reuse.

## Build the trial and control

Build from this branch combined with the current desktop integration. Use
the same signed USB-system layout and already admitted profile plan as the
working desktop set. Choose the exact Mesa output already staged in that
profile. Check that all paths under `nv_glass.runtime_store_paths` in the
candidate manifest exist on the SSD before activating the trial.

Add these flags to the desktop's existing RTX builder command. Keep its
operator public key, update signer, GSP firmware, storage and network options.

```sh
--session desktop --display-max 3840x2160 \
  --nv-display --nv-gsp --nv-drm \
  --waylandd-nv-dmabuf --waylandd "$WAYLANDD" --xwm "$XWM" \
  --nv-glass --nv-glass-icd "$NVK_MESA/share/vulkan/icd.d/nouveau_icd.x86_64.json"
```

The builder includes VKSUP and VKRENDER and pins the supplied NVK ICD. It
adds `/etc/nv-glass` and `/etc/waylandd-nv-no-layer`. The latter keeps NVK
Wayland buffers on the fenced import and VFB-snapshot path so the same
textures are visible to either compositor. For a CPU control set omit the
two Glass flags. Use the same monitor and boot arguments for both sets.

## Check the trial

- Confirm `DESKTOP_NV_GLASS_ATTACHED renderD130` in the boot log and growing
  `glass_frames` and `glass_bytes` in `bridge hardware nv-disp driver desktop stats`.
  Check both output 0 and output 1 rows. Check
  `bridge hardware nv-gsp ce-present status` and `glass_quarantined=0`.
  Move an app and the pointer across the seam. Check that both halves of
  the app and both taskbars appear on the expected monitor.
- Capture the primary front while moving and overlapping windows. Inspect
  the secondary monitor directly. Check color,
  geometry, cursor, taskbar, chrome and backdrop blur. Check a plain Wayland
  SHM app, an NVK Vulkan Wayland app through `vkdirect`, Chromium and an
  Xwayland app. Use an ordinary window for the capture. The trial withholds
  desktop captures after the capture-exclusion policy has protected a window,
  pending frame-specific mask metadata.
- Compare the same window geometry and workload for at least 20 seconds in
  each set. Record the change in completed presents, renderer and compositor
  CPU time, and the display copy and error counters. The window upload
  path uses CPU snapshots, so successful GPU rendering and presentation do
  not establish a window-ingest speedup.
- Toggle head 1 off and on with the existing `nv-disp driver desktop off1`
  and `on1` controls. Check that the desktop extent and renderer recover
  after each change. Restart into the control set and verify both heads.

## Fence regression rerun

For a matched comparison against `glass2`, use the same profile, Mesa ICD,
branch base, and builder flags. Select the patched kernel and rebuild
VKRENDER from this checkout. Confirm both artifact hashes in the new
manifest before building the signed trial set. Keep the known-good MSI
set available for rollback. Run idle first, then native Wayland vkcube,
Chromium, and Xwayland, in that order. Save boot logs and per-head
`glass_frames` and CE counters after each step.

`DESKTOP_RENDERER_RETRY` now includes the stage. An `nv_present` retry
comes from the handoff after the Vulkan fence has completed. Query,
backdrop, and layer stages can also retry when their snapshot changes.
`DESKTOP_NV_GLASS_FALLBACK` reports the submit or wait stage, Vulkan status,
and elapsed time. A pending wait expires after one second and leaves
the result off scanout. The old log printed the last successful Vulkan
result for that case.

Wayland's `producer fence timed out` means its imported buffer was still
busy at the snapshot deadline. Wayland continues to withhold its release.
The DRM poller now skips busy file locks, and blocking CPU_PREP waits on
fence references outside the file lock. Synchronous VM_BIND reaps earlier
EXECs on its own file while draining its bind queue. These changes remove
completion stalls that could affect both the renderer and a separate
client. Only a matched RTX run can establish which failure remains.

## Frame time and shell rerun

Start with the `glass3` profile and ICD on both 4K heads. Rebuild the
kernel, CWSUP/CWSHELL and VKSUP/VKRENDER from this checkout, using the
same builder flags. Keep the known-good CPU/CE set available for rollback.
Use `--nv-glass-no-blur` on one otherwise identical candidate to match
`glass3`'s effective blur setting. The old synchronous Glass path could
advertise blur but never enabled it for a frame. Both candidates should
show the wallpaper on each output and draw populated taskbars.

On each candidate, run the same native vkcube and software vkcube for
30 seconds each. Collect the following in the same time window.

- Before and after each run, save `bridge hardware nv-disp driver desktop stats`
  for both heads and record wall time. Compute per-head fps from
  the `glass_frames` delta, and CE time from the deltas of
  `ce_wait_us` and `ce_kicks`. Head 0's CE counters can include CPU
  fallback. Head 1's `glass3` counters give 3.21 ms per copy.
- Capture `DESKTOP_NV_GLASS_TIMING` lines from the boot log. Each group
  averages at least five seconds and 20 post-render handoff attempts.
  Set `BROOK_RENDER_NV_GLASS_TIMING=1` in the renderer or supervisor
  environment for detailed 20-attempt windows. Each report includes CPU capture for
  client, backdrop, chrome and overlay, CPU planning and submit, the fence
  wait, and the kernel present call including short EAGAIN retries. The
  separate GPU fields show input upload, atlas blur, quad drawing
  (including the glass pixels), and the output image-to-BO copy. These
  GPU times overlap the CPU fence wait. `gpu_n=0` means timestamps
  were unavailable. Early capture retries are logged separately.
- Run `bridge hardware nv-gsp perf status` before the workload and
  `bridge hardware nv-gsp perf watch 250 30` during it. Keep
  `perf_watch_done` and any state changes. Mask `0x100` is P8 and
  `0x1` is P0. If authorised for the trial, repeat the same load within
  the timed 60 s `bridge hardware nv-gsp perf boost public` window.
  Verify both the reported state and the GPU timestamp deltas. The watch
  skips samples while the device lock is busy, so retain its skipped
  count. Reboot into the CPU/CE control for the matched fps comparison.
- On both monitors check wallpaper, taskbar buttons and tray, an open
  Apps menu, a window dragged across the seam, and taskbar changes when
  windows open. Save a full capture and note which output owns the shell.
  Confirm Chromium and Xwayland windows still update and the copy
  and quarantine error counters stay at zero.

Glass now uses the software compositor's output-local wallpaper capture.
The optimal texture reuses the unchanged backdrop, which avoids a
66,355,200-byte upload per subsequent dual-4K frame. The Vulkan output
copy is still full-frame. A transient handoff failure can retry the
completed buffer for one refresh interval instead of recomposing it.
Hardware timings are required to establish which remaining phase limits
the frame rate and how the GPU's power state contributes.

## gnb4 timing follow-up

The blur-off `gnb4` run shows the intended wallpaper and taskbars. Both
cube paths still present at 2.7–3.1 fps. Head 1's cumulative CE wait
averaged 5.17 ms per copy. The four retained, complete `submit_us`
values are 55,063–55,507 µs. The shorter values ending at the log limit
are truncated. The old field includes plan building, resource import and
command recording as well as `vkQueueSubmit`. Its submit path imported
the same 66,355,200-byte output BO for every frame, and retirement
destroyed the import. The candidate retains one import for the context's
stable DMA-BUF, releasing it on replacement or teardown after fence
completion. The clock-state run reported P8 and PCIe Gen1 ×8 under load.

Repeat `gnb4` with the same pinned NVK, `--nv-glass-no-blur`, two heads,
and cube sizes. The new `DESKTOP_NV_GLASS_TIMING` lines share a boot-ms
`id` for each timing window. Save all four lines per ID.

- `capture`: scene, backdrop, chrome and overlay CPU time.
- `submit`: full prepare/submit CPU time, time in `vkQueueSubmit`, output
  imports and inputs carrying an explicit Vulkan wait fd. After warmup
  `imports=0` is the expected steady state. In this snapshot-based Glass
  path, `sync_inputs=0` also rules out a direct client producer semaphore
  in that Vulkan batch.
- `wait`: wall time in `vkWaitForFences`, retirement, and CE handoff.
- `gpu`: elapsed Vulkan timestamps by upload, atlas, draw and output copy.
  Compare their sum with the fence time. If GPU time dominates, check
  the largest stage and run a clock A/B. If fence time is much higher,
  inspect `nv-drm: glass_wait` for delay entering the wait, maximum
  scheduler sleep and age of the last completion pass on that DRM file.
  Age is an observation of the poller, not a hardware completion
  timestamp. The steady-state poll period is 1 ms with a nominal 20 ms
  cold interval. Long ages would indicate a delay beyond that cadence.

For the clock A/B, collect an unboosted 30-second cube run with
`bridge hardware nv-gsp perf watch 250 30`. Request
`bridge hardware nv-gsp perf boost public` once for the matched second
run. This is the public RM request for a timed 60-second boost. Save its
status, the in-load P-state and the renderer timing windows. Expiry
allows a same-boot return to the baseline. If P8 persists, report the
result as a boost request with no confirmed clock change. If the
observed state changes, compare GPU duration and presented fps across
the matched runs.

## gnb5 client upload follow-up

The blur-off control reached 55.3 fps with native vkcube and 50.6 fps
with the software path. P0 and PCIe Gen3 were observed under load.
The timed boost comparison was within 0.4 fps. Across 118 timing windows
in `gnb5-base-k.log`, median upload was 2.245 ms, atlas 0 ms, drawing
0.585 ms, and the optimal-image-to-output copy 2.907 ms.

The candidate's `gpu` records now include mean `upload_bytes` per
frame. Compare with the baseline at the same window sizes. Use each
of an idle desktop, a window with a small animated patch, and a cube
updating most of its frame. The candidate compares only CPU snapshots
whose kernel capture changed. It reuses the GPU texture for a kept
snapshot and uploads the changed bounding rectangle otherwise. A
padded 1600×1200 BGRA snapshot is 7,680,000 bytes of visible pixels.
An aligned 64×32 update transfers 8,192 bytes in the planner, excluding
the other layers. The existing Wayland and WM snapshot copies still
run for changed client frames. Time `submit_us` as well as upload
and overall present rate to check the CPU comparison's cost.

Keep the same workload and two-head layout for the blur comparison.
Record `atlas_us` and `draw_us` at rest, while moving a translucent
window, and over an animated background. The first measures the atlas
rebuild passes. The second includes the glass draw. Record atlas
tile rebuilds/reuses from desktop renderer stats, along with fps.
The gnb5 sample establishes the blur-off baseline only.

## Remaining copy contracts

The current CE already consumes Glass's pitch-linear output and copies
each head's crop to scanout. The intermediate copy is needed because
Mesa 26.0.6 NVK excludes color attachment support for
`VK_IMAGE_TILING_LINEAR`. Its `DRM_FORMAT_MOD_LINEAR` route creates a
tiled shadow, so it would retain a copy
(`src/nouveau/vulkan/nvk_image.c`). The current scanout rings are
pitch-linear. The next hardware candidate can export a color-renderable
block-linear image and have CE copy its per-head crops. That needs
format, modifier, pitch, plane offset and GOB geometry validated
against the kernel's PRIME metadata. The CE map must use the matching
PTE kind. Reuse the existing synchronous CE ticket and retain both the
source and the destination on uncertain completion. Start with a
known-pattern copy fixture for both crops and their seam, then enable
the present mode. Keep the current pitch-linear handoff as its fallback.

For client imports, the existing step-2 layer path gives CE a retained
client BO through `BROOK_SYS_WM_SET_NV_LAYER`. It is currently disabled
in Glass sets because a GPU-only WM client has no CPU snapshot for the
renderer. To combine them, advertise a Glass source capability and use
the desktop GPU source channel to pair a retained DMA-BUF and fence
with window incarnation and commit. Admit formats and modifiers per
device before omitting the snapshot. Release the producer buffer only
after Vulkan stops sampling it, and keep the step-2 CPU fallback lease
independent. Exercise renderer exit, rejected import, stale commits and
layer removal beside the first native and software cube proof.

## Handoff

The boot renderer captures the existing WM scene, rasterizes quads and blur
into an optimal Vulkan image, then copies the complete result into a linear
VRAM PRIME buffer. It waits for Vulkan completion before asking the kernel
to copy each output's crop into that head's scanout ring. Both crops use
the pitch of the complete desktop image. The nv-disp flipper owns each
scanout address and accepts the result only after CE completion.
The CE maps the validated VRAM range using Video-aperture PTEs and the
existing ordered BAR1 invalidate path. An uncertain CE completion retains
the source and excludes the affected scanout buffer from CPU fallback.

The new kernel entry points cover opt-in renderer attach, present and
detach. The NVIDIA-specific hooks query a linear PRIME backing, copy into
each scanout ring, and read the primary's completed front. Physical NVK,
dual-head CE scanout, blur and multi-application pacing are trial acceptance
items.

## vgla3 slot-latch trial

Use the same vgla3 set flags and stage the rebuilt kernel. Use the same
profile and NVK ICD for matched runs with Glass on and with CPU/CE
composition. Run native vkcube on each display, move it across the seam,
and repeat while opening and closing Chromium and Xwayland windows.
Capture any visible bands with their head, location and time.

A slot stays owned until the window channel reports matching offset, ISO
and idle state, then that head reports a later LOADV. The watchdog
handles missing LOADV confirmation through the existing output failure
path. The CPU presenter holds its last complete front while the layer
needed to fill a direct hole is missing or undersized. Glass still
copies a complete crop and CPU/CE still repairs accumulated damage.

Save the output of `nv-disp driver status` and `nv-disp driver desktop
stats` before and after each workload. The `nv_driver_latch` rows report
arm confirmation deferred at kick and LOADV stalls per head.
`nv-display: slot clear` records bring-up clears. `nv-display: slot write`
reports the first write and periodic writes with head, slot, row bounds
(end exclusive), frame age and copy path. Check both heads for steadily
advancing completion counts and any watchdog event.

The routine `nv-disp underflow` and `nv-disp driver status` replies use
cached state. Check `valid` before using the counters and inspect `live_heads`
for the live output mask. The underflow entries include the last successful
latch sample time in boot-relative milliseconds. The `live` suffix retains
the original direct diagnostic path for attended use.

## Static BAR1 scanout cadence

Static BAR1 gives each head a CPU-writable fallback slot and two slots for
Glass. After a flip latches, the driver holds its old front for one more
LOADV before that slot can be written again. With only two Glass slots, this
blocks every other refresh after warm-up.

The boot flag `nv-glass-extra-scanout=on` adds a third Glass slot per head when
the static BAR1 pool qualifies and the VRAM allocator can reserve 68 MiB of
RM-admitted VRAM between 256 and 512 MiB. The CPU fallback still uses its own
slot. The existing 186 MiB BAR1 pool size and CPU mappings stay the same.
The flag defaults to off.

1. Use the same build and two 4K60 displays in both arms. Keep BAR1 settings,
   client workload, and Xwayland DRI3 fixed. Start with the flag off, then
   stage the flag on and reboot with the same build.
2. In the second arm check for `nv-display: Glass extra scanout slots VRAM`
   in the boot log, four buffers per enabled head in
   `bridge hardware nv-disp driver desktop status`, and
   `glass_scanout_reserved_bytes` equal to 71,303,168 in
   `bridge hardware nv-gsp vm heap`.
3. For each arm, run a continuously changing native client at the same size,
   then repeat with Quake. Use `bridge hardware nv-disp driver desktop stats reset`
   before each 30-second interval and `bridge hardware nv-disp driver desktop stats`
   after it. Save every JSON line for both heads, and capture
   `DESKTOP_NV_GLASS_TIMING` for the same interval.
4. Compare `completes` with `loadv` per head. The target under continuous
   damage is one completion per refresh in steady state, or at least 95%
   over the interval, with no head loss, banding, or writes to owned slots.
   Compare `slot_busy` deltas with `ce_busy`, `aux_busy`, and stage timings.
   The top-level `stats_glass_retry` counts are lifetime totals since boot;
   use its `window` object (since the last `stats reset`) for an interval.
   The new slot can remove the ownership wait while GPU copies or CPU
   capture can still push a frame past its refresh.

## Material flicker under BG3 load

In the int30p load trace, 53 lease lapses switched backdrop blur off at a
leased-frame age of 502–572 ms. The renderer restored it 20–115 ms later.
CPU scanout violations and display underflows stayed at zero. This establishes
the lease-to-material link, while the recorded transitions alone cannot
classify the renderer's wait.

On NVIDIA, the same attached renderer's last accepted desktop frame holds
its blur-capable material for 2.5 seconds. The hold expires with the display
generation or renderer identity. Detach and capability withdrawal take effect
at the next compositor frame boundary. Scanout lease expiry and the existing
CPU presenter policy continue independently.

For an attended RTX comparison, keep BG3, its save, display modes and the
material setting fixed. Use the matching kernel and desktop renderer.
Capture a quiet minute and BG3's splash-to-menu period on both builds.

1. Sample `gpu glass status` before and after loading. Log
   `material_flips_per_minute`, `material_grace_active`,
   `backend_blur_recent`, and the `cpu_scanout` counters. Transient
   500–700 ms frame gaps should retain the Glass material. The CPU scanout
   violation counter should stay flat. `material_flips_per_minute` covers
   the current and previous 59 one-second buckets of Glass/opaque changes,
   including an explicit material toggle.
2. Keep `/tmp/brook-glass-stamps` present during the sample. Compare
   `submit`, `fence`, `present`, `flip`, and the new `defer` records
   on the monotonic clock. A `defer` reason of `no_damage` is a deliberate
   idle poll, with the normal 200 ms minimal keepalive. App cadence and
   overlay throttling have separate reasons. A long submit-to-fence interval
   measures wall-clock fence wait. Pair it with GPU job activity
   (`nv-gsp gpu stats`, when enabled) before attributing the interval to GPU
   execution. To attribute a gap to CPU scheduling, match a renderer thread's
   ready-to-dispatch delay from `sched timing watch PID` and `sched timing
   status` to that gap. An absent renderer stamp alone does not show why it
   was absent.
3. In a separate attended check, stop and let the supervisor replace Glass.
   Verify that the departed renderer loses its material grace on the next
   frame boundary and cannot donate it to the next renderer or a new output
   layout. The normal bounded detach recovery remains available and should
   end once the replacement attaches.
