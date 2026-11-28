# RTX 2080 VM_BIND page-size trial

The TU104 VM_BIND experiment selects 2 MiB or 64 KiB VRAM leaves where
virtual address, physical address and range alignment permit. A 2 MiB leaf
requires an unused PD0 entry. A PD0 with an existing child table can still
use 64 KiB leaves alongside 4 KiB leaves in distinct 64 KiB intervals.
GART, sparse reservations and unaligned portions use 4 KiB leaves. The
VM_BIND uAPI carries the kind and offsets, with no page-size field.
Experimental binds use the requested kind including pitch zero. The
supported TU102 uncompressed kinds are 0 through 6. The markerless build
keeps its existing placement and kind behavior.

Turing uses a 64 KiB LPT even when PD0 itself can hold a 2 MiB leaf. The
three trial modes ask RM for the same external VAS geometry and prefer
2 MiB physical alignment for allocations at least that large. The
allocator can fall back to the original alignment under pressure. The
application's VA may still prevent promotion.
[Turing VMM geometry](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmmtu102.c)
[NVIDIA r570 big-page selection](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/nvidia/src/kernel/gpu/mmu/arch/pascal/kern_gmmu_gp100.c)

A 2 MiB leaf has a zero high qword. A zero LPT entry lets the MMU fall back
to the SPT. Sparse or explicitly invalid LPT entries can mask the SPT.
Partial unmap preserves adjacent translations in a preallocated SPT.
The experimental 64 KiB and 2 MiB modes drain submitted work on all
channels in the VAS before an unmap, since a PD0 transition updates two
qwords. DMA backing is retained through framebuffer flush and GPU
invalidation. Failed or uncertain operations stop new work and retain
affected allocations until RM confirms teardown. A failed teardown holds
resources for the rest of the boot.
[Nouveau PTE encodings](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmmgp100.c)
[Nouveau dual-table state transitions](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmm.c)

## Operator recipe

Build the probe once with `nix-build tools/vulkan-probe-pkg`. Stage its
closure through the existing signed profile workflow. Use the same NVK ICD
and benchmark binary on each boot. Build three otherwise identical RTX
sets from this branch with the existing `--session desktop --nv-gsp --nv-drm`
flags and add `--nv-drm-pages 4k`, `--nv-drm-pages 64k` or
`--nv-drm-pages 2m`. Keep BAR1, Glass/blur, power and display settings fixed.
Omit `--nv-drm-pages` to restore markerless behavior.

Run each placement in a fresh process. Save stdout, the process PID and
the `nv-drm: pages pid=...` line emitted when its VAS closes. The debug
verb `bridge hardware nv-gsp vm pages` also reports acknowledged leaf
writes and split counts across all files since boot.

```sh
vulkan-memory-bandwidth --placement vram --mib 64 --samples 7
vulkan-memory-bandwidth --placement gart --mib 64 --samples 7
```

Each workload reads 64 MiB once per sample, reports a GPU timestamp median,
and checks 16,384 independently calculated output sums. The VRAM case
selects a non-host-visible device-local type. The GART case requires a
coherent host-visible type on a nonlocal heap. Texture and buffer are
uploaded in fixed 4 MiB slices. NVK's image requirements expose these
memory types for the sampled R32_UINT image used here. Effective logical
GB/s counts bytes requested by the shader. It includes access pattern and
cache effects, so gather and texture rates describe the workloads.
[NVK image memory requirements](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/nouveau/vulkan/nvk_image.c)

For interpretation, multiply acknowledged leaf counts by their leaf sizes.
The counts include all binds in the process, including transient driver
allocations. They do not describe the access mix of an individual shader.
Treat a mode with zero large leaves as a fallback. Compare 1080p Low and
4K BG3 using the same scene, present rate, and the distribution of EXEC
waits. A faster probe alone does not establish the cause of BG3 frame time.

Software smoke uses `--placement shared` with the lavapipe ICD. It checks
the shader and timing path without exercising hardware GPU page tables.
