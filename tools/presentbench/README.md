# brook-presentbench

A present-path benchmark that stands in for a game. Iterating on frame delivery with it takes
minutes, where a BG3 session takes 15. It renders BG3-sized frames (3840x2160 by default) with a
compute shader that changes every pixel every frame. The frame then goes out over one of six paths:

| path | what it is |
|------|------------|
| `x11-putimage` | Mesa sw WSI equivalent: PutImage in chunks of the X maximum request length (`--chunk-rows` forces a size) |
| `x11-putimage-atomic` | chunks into a pixmap, then one CopyArea to the window (the Brook atomic-present patch) |
| `x11-vk` | a real VkSwapchain on xcb (on Brook, inherits `MESA_VK_WSI_DEBUG=sw,noshm`: BG3's path) |
| `wl-shm` | N wl_shm buffers; `--shm-import` renders straight into them (VK_EXT_external_memory_host) |
| `wl-dmabuf` | linux-dmabuf: `--modifier linear|implicit|auto|linear-image|0xMOD`, `--placement vram|gart` |
| `wl-vk` | a real VkSwapchain on wayland (`--wsi-debug none` clears the session's sw flag) |

By default the game image is rendered in VRAM (`--render-mem vram`) and copied into the present
buffer, as Mesa's WSI does. `--render-mem same` renders straight into it. The CPU paths' staging
buffer is host-cached by default, as Mesa's sw WSI does (`--placement host|gart|bar`).
`--render cpu` needs no Vulkan at all: that is what QEMU runs, since its store has no Vulkan driver.

Other knobs: `--buffers`, `--mode fifo|mailbox|immediate`, `--damage X,Y,W,H`, `--fps`,
`--duration`/`--frames`, `--large-va 0|1` (sets `NVK_BROOK_LARGE_VA`, which needs the
`tools/mesa-nvk-pages-pkg` ICD), `--gpu-work` (extra shader ALU), `--x11-sync` (a round trip per
frame), `--putimage-rows` (Mesa's one-request-per-row partial path), `--no-fence-wait`.

## Tear detector

Each frame carries its frame number (24 bits plus a check byte, in 8 px black and white cells) in
marker blocks at the top, 1/4, 1/2, 3/4 and bottom rows, on both the left and the right.
- On the X11 paths, a second X connection takes a GetImage of the marker column at `--tear-hz`
  (jittered, so it cannot phase-lock to `--fps`). One request reads the whole column, so a sample
  that mixes frame numbers shows what Xwayland could commit between two PutImage chunks.
- `--decode FILE...` decodes PNG (bridge frame captures, weston-screenshooter), P6 PPM (QMP
  screendump) or `--decode-raw WxH` BGRX dumps. It finds the window itself; `--decode-origin X,Y`
  overrides that. Exit status 1 means a torn capture.
- The CPU paths also check their own rendered buffer every frame (`content_bad`).

## Output

Each run prints one JSON line (`brook-presentbench/1`) on stdout, and a summary on stderr unless
`-q` is given. The JSON holds:
- presents/s and the interval histogram (p50/p95/p99/max, plus `alt_pct`, the share of consecutive
  short/long pairs);
- CPU per frame (process, main thread and tear monitor);
- time blocked on buffers or acquire, frame callbacks, the present call, GPU fences and X round
  trips;
- GPU render and copy timestamps, and the commit-to-callback and commit-to-release latencies;
- PutImage chunks per frame and tear counts with examples;
- the dmabuf GEM domain and tiling (nouveau);
- `waylandd_delta`, every numeric field of the waylandd status file
  (`$XDG_RUNTIME_DIR` or `/tmp/brook-waylandd-*.json`) that changed during the run;
- `mono_start_s`/`mono_end_s` (CLOCK_MONOTONIC), for lining up with klog `DESKTOP_NV_GLASS_TIMING`.

`--hook-before`/`--hook-after` run a shell command around each run.

Stall watchdog: if no frame is presented for `--stall-s` seconds (2 by default; 15 before the
first frame), it prints `STALL path=... waiting=<buffer_release|frame_callback|acquire|present|gpu_fence|...>`
and each thread's `/proc/self/task/*/syscall` and `wchan`, writes the JSON line with `"stall":1`
and exits 3. `--loop N` repeats the run, which makes it a repro harness for intermittent stalls.

Exit codes: 0 clean, 1 torn frames or bad content, 2 setup failure, 3 stall.

## Matrix

`presentbench-matrix --quick` runs the BG3-relevant set for 7 s each, about 60 s in all:
x11-putimage, x11-putimage-atomic, x11-vk, wl-shm, wl-dmabuf LINEAR in GART and in VRAM, and wl-vk.
`--paths/--placements/--buffers/--seconds` build a cross product instead, `--case 'label|args'` adds
custom cases, and arguments after `--` go to every case. It writes `results.jsonl` and `table.txt`,
using python3 when the guest has it and bash otherwise.

## Tests

- `host-test.sh [ICD]`: headless Xvfb and weston of its own (never the user's session). It checks
  every path, that a forced PutImage tear is detected and the atomic path stays clean, `--decode`
  on a weston screenshot, and the watchdog against a SIGSTOPped compositor.
- `qemu_test.py`: a disposable QEMU desktop from an RTX file set (as
  `scripts/test_xwayland_input_qemu.py`), with cases rendered by `--render cpu`. QMP screendumps
  are decoded on the host, and the guest's own matrix run is included.
