# brook-gpu-clock-probe

Measures the GPU's shader (SM) clock on the GPU itself, in MHz. GSP-RM 570.144 for TU10x
exports no clock control (`nv-gsp clk status` lists what it does export), so this is the way
to read the clock on Brook.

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

## Build and tests

`nix-build tools/gpu-clock-probe`. It links only the repository's nixpkgs pin (glibc and
vulkan-loader, about 38 MB with its closure). The build runs `stats-test`, which checks the
arithmetic: overhead cancellation, preempted samples and a non-scaling counter failing.

Host validation on 19 Dec covered the method only, not the RTX numbers:

| Device | Driver | Probe | nvidia-smi `clocks.sm` | Result |
|---|---|---|---|---|
| Quadro K1200 | proprietary | 975 MHz cold, 1050 MHz warm | 954 MHz cold, 1032 MHz warm | Probe ~2% high in both states; tracks the clock step |
| K1200 GPU timer | | within 26 ppm of CLOCK_MONOTONIC | | |
| llvmpipe | | no stable cycle counter | | Correctly reports `self_check=FAIL` |
