# RTX fixed BAR1 overflow trial

Use the confirmed int29o Glass recipe with `--nv-drm-bar1-pool`. Its existing
admission reports a 48 MiB BAR heap through `GP_VRAM_BAR_SIZE`, and the live
allocator reports remaining bytes through `GP_BROOK_VISIBLE_FREE`. The display
layout and address mappings are unchanged.

When that pool is admitted, `VRAM|MAPPABLE` requests first try the pool. A
request that also allows GART can use system memory if the pool cannot fit it,
including requests larger than the pool. GEM_NEW and GEM_INFO return the actual
domain. Strict VRAM still returns ENOMEM on exhaustion. The
`bar_overflows` owner counter in `nv-gsp vm heap` tracks these placements.
The original `--nv-drm-bar1-vram` flag retains strict VRAM placement. The
marker-off placement and the fault-driven experiment retain their previous policies.

On the first monitored RTX boot check the 48 MiB admission and the Vulkan
host-visible, device-local heap. Capture owner GART fallbacks and BAR free
bytes. Run BG3 with the same ICD and display settings as the marker-off
control, then compare the frame timings and GPU EXEC residency. Leave the
larger scanout remapping trial parked until this comparison.
