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
allocator can fall back to the original alignment under pressure.

Mesa 26.0.6 NVK normally allocates device memory VA at its 4 KiB bind
alignment and issues one whole-BO VM_BIND at offset zero. Typed image
aliases can request 16 KiB. Either VA can have a different residue from
physical VRAM modulo 64 KiB, which prevents even interior large leaves.
The experimental ICD below prefers 2 MiB VA alignment for ranges of at
least 2 MiB and 64 KiB alignment for ranges of at least 64 KiB. If that
placement is unavailable it retries the original alignment. It applies
to ordinary non-GART allocations and leaves sparse, fixed and replay VA
allocation, BO size, kind and offsets intact.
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

### Invalidate and recovery

All page modes invalidate all addresses and translation levels of the
render VAS's VIDMEM root, on both the hub and GPCs. Nouveau TU102
uses the same scope for regular render VASes. BAR and display keep
their existing scope. The render path requests a system memory barrier
and global acknowledgement after an unmap, following RM's TU102
requirements for PTE downgrades. This includes demotion of a PD0 leaf,
whose stale directory entry must be invalidated as well as its leaves.
[TU102 flush](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmmtu102.c)
[RM r570 TU102 ordering](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/nvidia/src/kernel/gpu/mmu/arch/turing/kern_gmmu_tu102.c)

The previous `MMU invalidate failed: ok` message printed the defaults
from an unused RPC result. The MMIO failure line now identifies the VAS,
PID, root, register value and which wait failed. Render VASes allow 20 ms
for framebuffer drains under load. Both the render and BAR paths wait for
any outstanding invalidate before changing its registers. A VAS with an
uncertain bind still fails subsequent binds and EXECs on that file.
Closing any render VAS, including a markerless 4 KiB VAS, verifies RM
teardown and a fresh invalidate of its old root before its resources can
be reused. Reopen the render node to start
a fresh VAS. An outstanding command on the shared GPU register can still
prevent other VASes from flushing until the hardware becomes idle.

The `iou1` hardware run used stock NVK and markerless 4 KiB pages. It
recorded a render invalidate failure after several successful VAS frees.
The log did not record the hardware register or the failing VAS, so
teardown is a reproduction lead. The older vgla2 code continued after a
busy framebuffer at its 2 ms deadline. The AQ base refused that condition
and reported the same RPC defaults as it did for a trigger timeout.

## Operator recipe

Build the probe and optional trial ICD and stage their closures through
the signed profile workflow. The trial ICD is separate from the desktop
Mesa. Use its exact store path so the loader picks it for this command.

```sh
nix-build tools/vulkan-probe-pkg -o build/probe-ai
nix-build tools/mesa-nvk-pages-pkg -o build/nvk-ai
```

Use the same ICD and binary on each boot. Build three otherwise identical RTX
sets from this branch with the existing `--session desktop --nv-gsp --nv-drm`
flags and add `--nv-drm-pages 4k`, `--nv-drm-pages 64k` or
`--nv-drm-pages 2m`. Keep BAR1, Glass/blur, power and display settings fixed.
Omit `--nv-drm-pages` to restore markerless behavior.

Run each placement in a fresh process. Save stdout, the process PID and
the `nv-drm: pages pid=...` line emitted when its VAS closes. The debug
verb `bridge hardware nv-gsp vm pages` also reports acknowledged leaf
writes and split counts across all files since boot (`"cumulative":true`).
`bridge hardware nv-gsp vm census [pid]` reports the live state instead:
VRAM bytes on 4 KiB, 64 KiB and 2 MiB leaves per process, predicted from
nv-drm's mapping lists (nv_drm_page_census.h), with the cause of every
4 KiB byte (`small`, `va_misaligned`, `edges`, `max_shift`, `in_sparse`)
and of 64 KiB bytes that are not 2 MiB (`lt_2m`, `misaligned_2m`,
`edges_2m`, `max_shift`). With a pid it adds a size-class histogram and
the twelve largest mappings that still have 4 KiB bytes. `split_bytes`
counts partial-unmap remnants, whose demoted leaves the prediction does
not see.

```sh
export VK_DRIVER_FILES="<trial-mesa-store-path>/share/vulkan/icd.d/nouveau_icd.x86_64.json"
export NVK_BROOK_LARGE_VA=1
vulkan-memory-bandwidth --placement vram --mib 64 --samples 7
vulkan-memory-bandwidth --placement vram --mib 1024 --samples 7
vulkan-memory-bandwidth --placement gart --mib 64 --samples 7
```

Repeat with `NVK_BROOK_LARGE_VA=0` on the same ICD to control for VA
placement. The probe prints the source buffer GPU VA so the run can
confirm its alignment. Confirm nonzero large leaves on the aligned runs
before comparing bandwidth.

For the invalidate regression, repeat the Steam fossilize and BG3 shader
cache workloads with the same stock Glass ICD used for the baseline.
Capture the first `nv-drm: MMU vas=` line and the nearby waitstats if it
recurs. Start the independent bandwidth probe while BG3 owns a VAS and
repeat it after BG3 exits. A passing trial reaches BG3's menu with
acknowledged 2 MiB or 64 KiB leaves and lets the independent probe keep
binding. Compare against the matched explicit `4k` trial mode.

Each sample repeats full working-set sweeps in one compute dispatch.
The probe calibrates toward 60 ms of GPU time by default and reports the
minimum achieved GPU duration. Use `--target-ms` to change the target.
The probe reports separate medians from Vulkan GPU timestamps and from
host monotonic time around submit and fence wait. Setup, uploads and
output verification are outside both intervals. It checks 16,384
independently calculated output sums. The 1 GiB run needs a 1 GiB buffer
and a 1 GiB texture, plus staging and scratch storage. Buffer device
addresses let the shader access the buffer on devices that limit the
size of a single storage-buffer descriptor. The VRAM case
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

## Colour and depth compression (`nv-drm-compression`)

Boot flag `nv-drm-compression=on` (or the marker `/etc/nv-drm-compression`,
builder option `--nv-drm-compression`) is off by default. It is admitted only
with `nv-drm-pages` 64k or 2m on a TU10x, and only when RM's
`NV2080_CTRL_CMD_INTERNAL_MEMSYS_GET_STATIC_CONFIG` reports 1:1 comptag lines,
compbit backing enabled and a 64 KiB compression page (r570.144 layout,
`nv_gsp/nv_compression.h`). Otherwise compression stays off and the boot log
gives the reason (`nv-drm: compression off: ...`). `nv-gsp vm pages` reports
`compression`, `compression_status`, the RM fields and the leaf counters.

Under GSP-RM, RM backs all of VRAM with compbits at boot. Brook writes the
compressible kind (0x08-0x0e) and `COMPTAGLINE = 1 + PA[35:16]` (PTE bits
55:36) on each 64 KiB or 2 MiB VRAM leaf, as nouveau does. The PTE address
field of a video PTE is 35:8, so the comptag never reads as address bits.
GEM_NEW keeps a compressible kind only on a VRAM-only BO that is not
`MAPPABLE` (no GART fallback, kinds 0x07 and above 0x0e refused); others get
the uncompressed kind. VM_BIND keeps it only when the whole binding gets
large leaves (64 KiB aligned VA, physical address and size, no sparse region
underneath) and demotes it otherwise. Compressed BOs cannot be CPU mapped or
PRIME exported. L2 is flushed (`NV_UFLUSH_L2_FLUSH_DIRTY`) before a
compressed BO is first used and before its VRAM returns to the heap. A
partial unmap splitting a compressed large leaf keeps the kind and the
comptag line in each surviving 4 KiB piece (`split_compressed`); NVK's
dedicated allocations are never partly unmapped. `nv-gsp vm census` adds
`compressed_bytes`, `compressed_maps` and VRAM bytes per PTE kind (`kinds`,
decimal keys: 9 generic, 10 S8, 11 Z16, 12 S8Z24, 13 ZF32_X24S8, 14 Z24S8).

NVK enables compression on a private GETPARAM (`0x42524f4f4b000002`) in the
trial ICD built with `nix-build tools/mesa-nvk-pages-pkg --arg compression
true`; the nouveau uAPI version stays 1.4.0, because 1.4.1 also enables the
transfer queue. `NVK_BROOK_NO_COMPRESSION=1` turns it off per process.

**RTX: opt-in only since T31.** T31 sets name the stock desktop NVK ICD in
`/etc/steam-vk-icd` again: in BG3 no compression mode beat stock (T33, 17 Dec:
stock 49.7 updates/s against 44.3-48.7 for kindoff/color/z16off, most of the
loss from the dedicated-allocation change; mode `all` corrupted colour). The
compression ICD stays in the profile; opt in per launch with `VK_DRIVER_FILES`
set to its JSON (`share/brook/nvk-compress-icd/...` in the T30 profile), which
brook-steam does not override. The T30 arrangement was:

**RTX default (T30).** The RTX Steam ICD is `nix/rtx-nvk-compress-icd.nix`
(this package with the compression patch); `nix/rtx-t30-profile.nix` carries
it and the boot set's `/etc/steam-vk-icd` names its JSON, so Steam and its
game containers load it. The kernel side comes from the image's Trial 2c
selector (`/etc/rtx-trial2c-bg3-defaults` = `4`: `nv-drm-pages=2m` and
`nv-drm-compression=on`, subject to admission). A/B without touching launch
options: `NVK_BROOK_NO_COMPRESSION=1` for one process (ICD side), or a saved
`nv-drm-compression=off` boot override in Settings (kernel side, next boot;
the GETPARAM then answers 0 and VM_BIND refuses compressed kinds).

**Why not report uAPI 1.4.2.** In Mesa 26.0.6 the version gates two things:
`>= 1.4.1` turns on NVK's transfer queue (`winsys/nouveau_device.c:532`, a
copy-engine queue that relies on Linux CE fixes Brook has not validated) and
`>= 1.4.2` sets `has_compression` (`nvkmd_nouveau_pdev.c:104`). Raising the
version would advertise the transfer queue as well, so Brook keeps 1.4.0 and
the private GETPARAM, which also answers honestly when admission failed.
