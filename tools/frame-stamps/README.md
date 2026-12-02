# Frame stamps: one bad BG3 cycle on one clock

Three stamp logs, all on CLOCK_MONOTONIC ns, joined by `brook-frame-merge.py`:

| log | enable | default path |
|---|---|---|
| NVK + X11 WSI (aq-h ICD) | `NVK_BROOK_FRAME_STAMPS=1`, or `NVK_BROOK_SYNC_STAMPS=1` for GPU CB stamps as well | `NVK_BROOK_SYNC_STAMPS_OUT`, else `/tmp/nvk-sync-<pid>.log` |
| waylandd (int30o) | `BROOK_WAYLAND_STAMPS=1` or marker `/tmp/brook-wayland-stamps` | `/tmp/brook-stamps-waylandd-<pid>.jsonl` |
| Glass (int30o) | `BROOK_GLASS_STAMPS=1` or marker `/tmp/brook-glass-stamps` | `/tmp/brook-stamps-glass-<pid>.jsonl` |

The NVK log format is in `tools/mesa-nvk-pages-pkg/README.md` ("Frame stamps");
the waylandd and Glass formats are in the int30o notes.

Joins: WSI image -> dma-buf inode (the `swapchain` line) -> waylandd `commit`/`offer`
with that inode -> the offer's Glass commit id -> Glass `latch`, `present`, head-0
`flip`, `safe` -> waylandd `release` -> WSI `idle` (X Present serial). GPU CB stamps
are mapped from the GPU timer with the ICD's `cal` samples (Brook GETPARAM
`0x42524f4f4b000003`, int30o kernel); without them, with the lower envelope of
GPU start minus CPU submit (an upper bound on the offset, good to tens of us when the
GPU is idle at submit).

```sh
python3 tools/frame-stamps/brook-frame-merge.py --nvk nvk-sync-1234.log \
    --wayland brook-stamps-waylandd-56.jsonl --glass brook-stamps-glass-78.jsonl \
    [--gap-ms 60] [--limit 10|0] [--from-s S --to-s S] [--sc HANDLE] [--wm ID] \
    [--json gaps.jsonl] [--drift-csv drift.csv] [--plot drift.png] [--summary-only]
```

Output: the swapchain's actual present mode and image count, clock mapping, probe
cost, class counts (also split by Glass latch mode when the run toggled it), then per
gap > `--gap-ms` the merged timeline (ms from the previous present's entry) and, for
a blocking acquire, the release chain of the awaited image. Classes:

- `starvation`: vkAcquireNextImage blocked for >= half the gap and the WSI present
  thread was not in a FIFO Complete wait for most of that block (waiting for Idle /
  the release point);
- `fifo`: the acquire block overlapped the present thread's wait for
  CompleteNotify for >= half its length;
- `app_cpu` / `app_gpu`: neither; the game thread was outside acquire and present
  (`app_gpu` when GPU CBs were busy for >= half the gap).

Last, a per-second table of waylandd frame-clock tick phase against the head-0
raster start derived from each Glass flip (detection time minus line x frame
period / vtotal), with the flips, long gaps and latch mode in that second: a
free-running 16.667 ms clock drifting against vblank shows as a phase walking
through 0..1. `--plot` needs matplotlib.

`test-brook-frame-merge.py` builds a synthetic session with one gap of each class
and checks the classification, joins, clock mapping and drift table.
