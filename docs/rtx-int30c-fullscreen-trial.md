# RTX fullscreen CE copy

Use a matched kernel, Glass package, and Wayland package. The boot flags
default off. The feature journal requires a loader built from this branch.
Keep the confirmed boot entry available for rollback.

| Arm | Feature settings | Success evidence |
| --- | --- | --- |
| Baseline | All off | Same output modes and client settings as the control run |
| Glass cadence | `nv-glass-extra-scanout=on` | Three slots on each active head. Compare completed presents with LOADV over 30 seconds of steady damage. Target at least 95% of refreshes. |
| Regional draw | `nv-glass-regional-draw=on` | Compare partial frames and pixels shaded with matched window movement and idle load. Confirm no stale pixels after resize or presentation failures. |
| Fullscreen copy | Extra slots on, `nv-glass-fullscreen-copy=on`, one enabled head | `stats_fullscreen_copy.copies` rises and the output stays visible. Alt-Tab, an overlay, an incompatible buffer, or enabling a second head restores normal composition. |

Use `bridge hardware nv-disp driver desktop status`,
`bridge hardware nv-disp driver desktop stats`, and
`bridge hardware nv-gsp vm heap`. Capture every JSON line. Use a native
Wayland Vulkan client that exports a pitch-linear VRAM DMA-BUF at the
scanout size (build with `--waylandd-nv-dmabuf` and launch via
`/boot/bin/vkdirect`), then compare the same workload with the copy flag off.
Keep BAR1, scale, refresh, and client settings matched. Capture outside
the timing interval, and check visibility independently on the monitor.

The CE copies directly from the eligible opaque client buffer into a
scanout slot, skipping the Vulkan composite and full output copy. The
existing scene, overlay, slot ownership and time-out checks still apply.
The fullscreen path currently needs exactly one enabled head. Regional draw bounds Vulkan composition and the GPU output copy to
tracked damage. It still copies the retained linear output to complete
scanout slots through CE. Per-head CE damage, Xwayland DRI3, and measured
60 Hz operation need further validation.
QEMU covers software fallback. Hardware acceptance needs the RTX.
