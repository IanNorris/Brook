# brook-gpu-clock-probe

Measures the GPU's shader (SM) clock on the GPU itself, in MHz. On Brook, `nv-gsp
perf clock` asks the GSP firmware for the graphics clock; this probe is the independent check of that
number, and the way to read the clock on a GPU or firmware where that query is not known.
`--bandwidth` is a second mode: it measures VRAM copy bandwidth, which shows the memory clock (below).

## Method

One workgroup of 64 invocations runs a dependent FMA chain. Invocation 0 reads the SM cycle
counter before and after the chain, using `clock2x32ARB()` (VK_KHR_shader_clock, subgroup scope).
Two GPU timestamps (`vkCmdWriteTimestamp` × `timestampPeriod`) bracket the dispatch.

- **Ratio estimate.** Cycles ÷ ns. This reads slightly low, because the timestamps also cover
  the launch.
- **Difference estimate.** Runs of N and 2N iterations are paired, and the probe computes
  (cycles₂ₙ − cyclesₙ) ÷ (ns₂ₙ − nsₙ). This cancels the fixed launch and timestamp overhead.
- **Self-check.** The two estimates must agree within 5% over at least half the pairs, or the
  probe prints `self_check=FAIL` and exits 4. A counter that does not count loop cycles fails
  it, such as a ns timer or a read hoisted out of the loop.
- **Clean pairs.** A pair is clean when each run's cycles per iteration is within 3% of the best
  run of its length. A run that was preempted or migrated has a higher figure (the SM counter
  keeps running) and is dropped.
- **Timer check.** The probe compares the GPU timestamp with CLOCK_MONOTONIC over 1 s
  (`GPU_CLOCK_TIMER`), so a mis-scaled GPU timer is visible instead of silently skewing the MHz.

**Which counter NVK reads.** Mesa 26.0.6 (the pinned tree) and 26.3.2 (BG3's ICD) both expose
`shaderSubgroupClock` and `shaderDeviceClock` on Turing (`nvk_physical_device.c`). NAK lowers
both scopes (`nak_nir.c`, `nir_intrinsic_shader_clock`) to CS2R of `SV_CLOCK_LO`/`SV_CLOCK_HI`
(0x50/0x51). Those are SR_CLOCKLO/HI, the per-SM cycle counter (PTX `%clock64`), not the global
ns timer. The lowering rereads HI until it is stable, with `ssa_bar` between loads.

## Use

```
brook-gpu-clock-probe [--samples 20] [--interval-ms 200] [--target-ms 2] [--warm-ms 0]
                      [--timer-check-ms 1000] [--device INDEX]
brook-gpu-clock-probe --bandwidth [MiB] [--samples 20] [--interval-ms 200] [--warm-ms 0]
                      [--timer-check-ms 1000] [--device INDEX]
```

- **Device.** The first NVIDIA device is used, else device 0.
- **Duty cycle.** Each pair is about 3 ms of a single workgroup at the lowest queue priority,
  every `--interval-ms`. That is well under 2% of one SM at the defaults, so it can run beside
  a game.
- **`--warm-ms`.** Before each timed run, fills the GPU (4096 workgroups) for about that long, so
  an idle GPU leaves its idle clock first. Use it only when nothing else is running.

Output lines:

```
GPU_CLOCK_PROBE device="..." vendor=0x10de driver=... timestamp_period_ns=1.000
GPU_CLOCK_TIMER gpu_ns=... cpu_ns=... gpu_vs_cpu_ppm=-26 bound_ppm=61 timer=ok
GPU_CLOCK_PLAN iterations=N,2N warm_iterations=... samples=... interval_ms=...
GPU_CLOCK_SAMPLE i=0 cycles=a,b ns=a,b mhz=a,b cycles_per_iteration=a,b
GPU_CLOCK_SUMMARY ratio_mhz_p50=... ratio_mhz_max=... diff_mhz_p50=... clean=k/n
                  cycles_per_iteration_best=... agreement_pct=... self_check=ok
```

**Exit codes:** 0 ok, 1 usage, 2 Vulkan failure, 3 no shader clock or timestamps, 4 self-check
failed.

`diff_mhz_p50` is the best single figure. `ratio_mhz_max` is the least disturbed ratio. Under
heavy load, a time slice of another context between the first timestamp and the shader start
inflates ns but not cycles, so p50 can read low while the max does not.

## Bandwidth mode (`--bandwidth [MiB]`)

Shows whether the GDDR6 is at its full memory clock. Brook reads no memory clock,
and bandwidth scales with the memory clock.

**What it measures**
- **Buffer.** One buffer of `MiB` (default 256, 16-2048) in a memory type that is `DEVICE_LOCAL`
  and not `HOST_VISIBLE`, so it is VRAM, not the BAR window or system memory. The first half is the
  source and the second half the destination.
  - A driver with no such type (lavapipe) falls back to the first device-local type and prints
    `fallback=yes`.
  - If the allocation fails for lack of VRAM (a game holding most of it), the probe halves the
    size and prints `GPU_BANDWIDTH_RETRY`.
- **Two copies, each timed by GPU timestamps around a single submit:**
  - `compute`: a 16-byte-per-invocation streaming copy shader (`bandwidth.comp`);
  - `copy`: `vkCmdCopyBuffer` of the same range.
- **Units.** GB/s = (bytes read + bytes written) / GPU ns, with GB = 10^9. This is how a streaming
  copy is usually quoted against the card's peak.
- **Warm-up and samples.**
  - The buffer is filled once.
  - At least 3 untimed runs of each copy follow; `--warm-ms` keeps them going back to back for that
    long, so an idle memory clock can ramp first.
  - Then `--samples` pairs, one pair every `--interval-ms`.
  - The summary gives the median (`_p50`) and the best (`_max`).

**Load and duty cycle**
- The queue has the lowest priority (0.0), as in the clock mode. The shader clock extension is not
  needed.
- At the default 256 MiB, one run is about 0.7 ms on a 2080 at full speed and about 13 ms at
  405 MHz. `longest_run_ms` and `within_50ms` report the longest run.
- With 20 samples every 200 ms, that is under 1% of the GPU's time at full clock. It can run beside
  BG3.
- **Under BG3 the reading is shared bandwidth.** The probe gets what the game leaves, and a time
  slice of the game inside a run inflates its ns. A low `_p50` under load does not by itself mean
  a low memory clock. Read `_max`, and compare with the idle run with `--warm-ms`.

**Output**

```
GPU_BANDWIDTH_PROBE device="..." vendor=0x10de driver=... timestamp_period_ns=1.000
GPU_CLOCK_TIMER ... timer=ok
GPU_BANDWIDTH_MEMORY type=7 flags=0x1 device_local=1 host_visible=0 heap=0 heap_mib=4096 heap_flags=0x1
                     heap_device_local=1 fallback=no
GPU_BANDWIDTH_PLAN buffer_mib=256 copy_mib=128 bytes_per_run=268435456 groups=32768 warm_runs=3 samples=20 interval_ms=200
GPU_BANDWIDTH_SAMPLE i=0 compute_ns=... copy_ns=... compute_gbps=... copy_gbps=...
GPU_BANDWIDTH_SUMMARY compute_gbps_p50=... compute_gbps_max=... copy_gbps_p50=... copy_gbps_max=...
                      longest_run_ms=... within_50ms=yes
GPU_BANDWIDTH_JSON {"device":...,"memory":{...},"compute_gbps_p50":...,"copy_gbps_p50":...,"compute_gbps":[...],"copy_gbps":[...]}
```

`GPU_BANDWIDTH_JSON` is one line with every summary field, the memory type and the per-sample
arrays. Exit codes: 0 ok, 1 usage, 2 Vulkan failure or no device-local memory.

**Reading it on the RTX 2080.** Peak is 448 GB/s, at the 7000 MHz level as Windows tools show it
(14 Gbps GDDR6). The Windows levels are 7000/6800/5000/810/405 MHz, and bandwidth scales with
them. Use the larger of `compute_gbps_p50` and `copy_gbps_p50` at idle with `--warm-ms`:

| GB/s | Memory clock |
|---|---|
| ~350-420 | Full (7000/6800). The memory is not the limit |
| ~250-300 | The 5000 MHz level |
| ~40-60 | The 810 MHz level: Brook leaves the memory near idle clock |
| < ~30 | The 405 MHz level (deepest idle) |

The streaming efficiency (about 80% of peak on the K1200 below) is assumed to carry over.



`nix-build tools/gpu-clock-probe`. It links only the repository's nixpkgs pin (glibc and
vulkan-loader, about 38 MB with its closure). The build runs `stats-test`, which checks the
arithmetic: overhead cancellation, preempted samples and a non-scaling counter failing.

Host validation on 19 Dec covered the method only, not the RTX numbers:

| Device | Driver | Probe | nvidia-smi `clocks.sm` | Result |
|---|---|---|---|---|
| Quadro K1200 | proprietary | 975 MHz cold, 1050 MHz warm | 954 MHz cold, 1032 MHz warm | Probe ~2% high in both states; tracks the clock step |
| K1200 GPU timer | | within 26 ppm of CLOCK_MONOTONIC | | |
| llvmpipe | | no stable cycle counter | | Correctly reports `self_check=FAIL` |

Bandwidth mode, 19 Dec. The K1200 peak is 80 GB/s (128-bit GDDR5 at 5 Gbps), and nvidia-smi
showed the memory at its 2505 MHz maximum:

| Device | Memory type | compute p50 | copy p50 | Longest run |
|---|---|---|---|---|
| Quadro K1200, 256 MiB | type 7, `DEVICE_LOCAL` only, heap 0 (4096 MiB) | 65.9 GB/s (82%) | 62.1 GB/s (78%) | 4.3 ms |
| Quadro K1200, 64 MiB, `--warm-ms 300` | same | 66.3 GB/s | 62.5 GB/s | 1.1 ms |
| Quadro K1200, 1024 MiB | same | 65.5 GB/s | 63.2 GB/s | 17 ms |
| llvmpipe (`VK_DRIVER_FILES=lvp`) | type 0, flags 0xf, `fallback=yes` | 16.2 GB/s | 28.6 GB/s | 17 ms |

The clock mode's output is unchanged: the same lines and fields as the 0.1 build before
`--bandwidth`, and the same K1200 reading of 1050 MHz.
