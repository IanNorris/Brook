# RTX static BAR1 client pool

Build the confirmed RTX Glass set with `--nv-drm-bar1-pool`. The flag requires
desktop NV display, GSP autostart, renderD130, BAR1 identity and CE present. It
conflicts with the existing BAR1 modes and RM display. Use the same flag set
without the pool for the control. The marker is recorded in
`manifest.json` under `initrd.etc`.

For the BG3 trial, add `--nv-drm-bar1-program bg3 --nv-drm-bar1-max-bo-kib 2048`.
NVK sees a 186 MiB heap for the allowed executable when admission succeeds.
Smaller requests still try the pool, including exactly 2 MiB. Larger
requests bypass it and use GART when allowed. See
[the heap fields](nv-bar1-fixed-overflow.md) for the owner census.

On the qualified 256 MiB BAR and fixed 34 MiB slot geometry, the CPU windows
are [34, 68) and [102, 254) MiB. Both windows map one consecutive 186 MiB
VRAM span aligned to 2 MiB. Each allocation fits within its window, so the
largest possible individual BAR allocation is 152 MiB. The physical scanout
offsets are unchanged. An eligible request may use GART when it cannot fit.
Strict VRAM requests fail with ENOMEM. CPU mappings use prepared WC pages and
the existing drain path before EXEC. They have no BAR slot fault handler.

The kernel mounts the initrd and prepares WC for the valid pool marker
before starting the APs or bringing up the display. The display backend excludes
the prepared windows from CPU access from that point onward. After identity
and WC admission, CE comes up and the live display lock protects validation,
repointing, invalidation and read-back on both windows. The pool is published
before renderD130 opens. If programming or invalidate fails, the pool is
withheld and its backing remains reserved until reboot. RenderD130
falls back to the default GART placement. The software presenter still
uses the retained slots.

## Display access audit

| Path | Pool-mode behaviour |
| --- | --- |
| CPU presenter, both heads | Uses A and C. Can update the sole scanning buffer in place after pending ownership clears. |
| Glass and CE | GPU-VA copies into the other two slots on each head. A and C are reserved for software so an uncertain CE write cannot quarantine a CPU fallback slot. Full CE copies initialize their destination before each flip. |
| Software CE repair and spot verify | Software presentation in pool mode uses A/C and bypasses software CE. The legacy completion path also rejects a null CPU alias. |
| Slot clears and test fills | CPU clears use existing aliases only. Standalone test fills that overlap a reclaimed window are refused by the BAR1 range guard. Status reports `blocked_test_fills` and the first blocked fill is logged. |
| Boot splash, TTY, panic, GOP compositor | Use the firmware surface A at BAR1 offset zero. Panic makes a best-effort arm of A. The push ring, instance memory and drain word stay identity mapped. |
| DP reconnect and restore | Existing routes and physical scanout offsets are retained. Repaint uses existing presentation paths and the address guard applies to rebuilt aliases. |
| Software direct hole and captures | The legacy hole path is disabled in this mode. Software captures use the compositor image. Glass capture of a CE-only front uses separate readback CE objects and GART staging. A capture timeout leaves presentation running. A later capture can reuse staging only after the old semaphore completes. The protection-epoch checks remain in the compositor. |
| Read-only display dump | CPU-visible slots use their aliases. CE-only slots read through PRAMIN, with the existing torn-frame detection. |
| BAR1 probes | Identity probes use A, C and instmem. The pool validates every leaf before writing it and tests read-back through each new window. |

## RTX trial

Keep the monitors awake for the first boot. Collect the `nv-drm: static BAR1
186 MiB` line and run `nv-gsp vm heap`, `nv-gsp vm census [pid]` and
`nv-gsp perf status` to check capacity, free bytes, owner BAR bytes and GART overflow
counters. Check the two display heads with `nv-disp driver desktop stats`.
Compare an NVK Vulkan memory-type listing with the marker-off control. Run
vkcube on both heads and take a frame capture. Restart Glass while vkcube
runs and check the A/C software fallback and Glass recovery on both heads.

Run the BG3 control and candidate at the same preset and display mode. Capture
the same number of GPU EXEC jobs in each. Compare constants and vertex
residency, the BAR owner counters, and presents per second. The NVIDIA MMIO,
panel timing, panic surface and real NVK placement require the RTX.
