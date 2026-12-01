# RTX fullscreen CE copy

Use a matched kernel, Glass package, and Wayland package. The boot flags
default off. The feature journal requires a loader built from this branch.
Keep the confirmed boot entry available for rollback.

| Arm | Feature settings | Success evidence |
| --- | --- | --- |
| Baseline | All off | Same output modes and client settings as the control run |
| Glass cadence | `nv-glass-extra-scanout=on` | Three slots on each active head. Compare completed presents with LOADV over 30 seconds of steady damage. Target at least 95% of refreshes. |
| Regional draw | `nv-glass-regional-draw=on` | Compare per-head copied bytes, partial copies and unchanged-head skips during window movement. Check for stale pixels after resize, software takeover and CE retry. |
| Fullscreen copy | Extra slots on, `nv-glass-fullscreen-copy=on` | `stats_fullscreen_copy.copies` rises and the output stays visible. Alt-Tab, an overlay on the target head, or an incompatible buffer restores composition. |
| Fullscreen copy with a sibling | Also enable `nv-glass-regional-draw` | A fullscreen client on either head can bypass composition when the other head retains the last accepted scene. Move a window on the other head and verify it promptly redraws. |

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
On a two-head layout, the fullscreen path leaves an unchanged sibling
head scanning its last accepted scene. A frame that changes that sibling
is drawn with the ordinary compositor path. Leaving bypass forces a full
composed output before regional repair resumes. Regional draw bounds Vulkan composition and the GPU output copy to tracked
damage. Each head copies the current damage plus changes missed by the
selected slot. A head with no changes keeps its current scanout. A missed
frame, new renderer, layout change or software takeover forces a full
repair. Compare `glass_bytes` in `stats_ce` and `glass_partial` and
`glass_unchanged` in `stats_glass_damage` for both heads. Check the opposite head remains correct when
damage crosses the seam and when one head misses a frame.
Xwayland DRI3 integration and a measured 60 Hz need separate validation.
QEMU covers software fallback. Hardware acceptance needs the RTX.
