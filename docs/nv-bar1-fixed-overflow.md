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

For the BG3-only run, add `--nv-drm-bar1-program bg3` to the set builder.
Repeat the flag for each eligible executable. The marker carries one exact,
case-sensitive ELF basename per line. Confirm the name against
`/proc/<pid>/exe` for the actual game process. An empty marker or the old
`1` marker allows all programs. Other clients see a zero-sized BAR heap and
use the default GART placement for mappable allocations. Selection follows
the calling process even when render file descriptors are shared.

For the size-capped trial, add `--nv-drm-bar1-max-bo-kib 2048`. An eligible
request of exactly 2 MiB still tries the pool. A larger request skips it
and goes to GART if allowed, or returns ENOMEM for VRAM-only. NVK still
sees the same 48 MiB heap. The option writes `max-bo-kib=2048` alongside
the executable names. Omitting that line leaves admission uncapped.

`nv-gsp vm heap` reports page-rounded BO bytes held in `bar_pool_bytes`.
The cumulative histogram `bar_sizes` uses the bounds and field order in
`bar_size_limits_bytes` and `bar_size_fields`. The last bound, `null`,
means above 8 MiB. Pool and overflow counts track successful backing
allocations. Oversize counts track requests sent past the pool, including
VRAM-only failures. Follow `owner_next_offset` with
`nv-gsp vm heap <offset>` when the owner list spans multiple pages.

On the first monitored RTX boot check the 48 MiB admission and the Vulkan
host-visible, device-local heap. Capture owner GART fallbacks and BAR free
bytes. Run BG3 with the same ICD and display settings as the marker-off
control, then compare the frame timings and GPU EXEC residency. Leave the
larger scanout remapping trial parked until the size-capped comparison
shows whether the small BO classes still overflow.
