# Native VRAM source admission

The combined AU branch joins Xwayland DRI3/Present `e320144f` with the
changed-pixel and fenced NVIDIA source graft. Its admitted source remains
LINEAR, untiled, CPU-mappable GART. Device-local VRAM needs a complete
fallback/readback path and a measured external-image import contract before
admission can expand. The combined host gates do not establish physical AU
acceptance. [Current source contract](rtx-glass-client-source.md)

## Allocation identity and placement

The pinned Mesa 26.0.6 WSI native-image path allocates dedicated exportable
image memory using `wsi_select_device_memory_type`. NVK LOCAL memory requests
VRAM with GART fallback when VRAM exists. CAN_MAP is a separate requirement.
Brook tries VRAM first for that domain combination. A LINEAR modifier says
how pixels are arranged and provides no CPU-mapping guarantee. The relevant
cached Mesa source is `/nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source`,
in `src/vulkan/wsi/wsi_common_x11.c`, `wsi_common_drm.c`,
`src/nouveau/vulkan/nvk_device_memory.c` and
`nvkmd/nouveau/nvkmd_nouveau_mem.c`. These are pinned local source findings.

Brook's `GemNewIoctl` always assigns a map token, including for VRAM without
MAPPABLE. `GemInfoIoctl` returns that token. `NvDrmMapBacking` requires the
MAPPABLE domain bit before mapping VRAM through `NvGspMapVisibleVram`.
The existing BAR1 aperture cannot make arbitrary local WSI memory mappable.
Neither a nonzero token nor LINEAR is sufficient to permit CPU fallback.
[Allocation and GEM_INFO](../src/kernel/src/nv_drm_core.h)
[Mapping](../src/kernel/src/nv_drm.cpp)

PRIME import already preserves the backing's domain, tiling and size in a
reference-counted Shared object. Import into the same DRM file returns the
existing handle. The exporter may close while the DMA-BUF, importer and
mapping keep the backing alive. Same-backend checks and NO_SHARE restrictions
must survive any extension. Provider cache identity must use the actual
DMA-BUF backing identity and retain its own reference, never a numeric fd or
handle reused after close. [PRIME](../src/kernel/src/nv_drm_prime.h)

The combined provider reports rejected domain, tile mode, tile flags, map
token, stride, offset, size and modifier. Its status adds refusal count and
maximum producer wait. This makes the first actual rejected allocation
observable without weakening admission. [Provider](../tools/waylandd-pkg/waylandd.c)

## Bounded next import contract

An initial native VRAM extension should support one-plane XR24/AR24, zero
tile mode and kind, and explicit LINEAR or an implicit modifier independently
confirmed untiled by GEM_INFO. NVIDIA block-linear remains rejected. The
current wire's Intel X/Y tiled flags and Intel tile-row extent arithmetic
cannot describe NVIDIA block-linear memory. Extending the modifier wire is
a separate change. [Wire](../src/shared/gpu_window_channel.h)
[Vulkan importer](../tools/vulkan-compositor-pkg/quad_pass.c)

Use the imported Shared domain and extent as authoritative. Validate width,
height, byte stride, plane offset and overflow-safe last-row extent before
creating a Vulkan image. Query external DMA-BUF image import support for the
exact format, tiling and sampled-image usage. Preserve dedicated-allocation
requirements, memory-type intersection, binding alignment and imported
allocation bounds. Require Vulkan's subresource row pitch and offset to
match the offered layout. The existing width-from-stride retry is bounded
by those same checks. A successful GEM import alone proves none of these
Vulkan properties. [Vulkan importer](../tools/vulkan-compositor-pkg/quad_pass.c)

The import candidate must have a usable fallback before ACK. The current
provider CPU snapshot is used for rejected renderer imports, unsupported
scene shapes and retained content. Ordinary local VRAM cannot supply it.
Admitting only MAPPABLE VRAM would leave default native WSI unresolved and
would still need a checked coherency path. [Provider](../tools/waylandd-pkg/waylandd.c)

Two scoped readback designs merit implementation after the import contract
is measured. A renderer-owned Vulkan readback can use the already imported
image and serialize sampling, readback and external ownership release.
It requires an authenticated snapshot result tied to the offer incarnation
and a defined fallback when image import itself fails. A kernel copy-engine
readback can import a bounded PRIME handle and copy validated untiled rows
to a pinned GART destination. It needs producer-writer waiting, independent
source/destination lifetime references, completion tickets and sticky failure
handling. The current CE supports sysmem-to-VRAM and VRAM-to-VRAM display
copies. AB's scanout `capture_phys` is not a generic client readback API.
[Current CE contract](../src/kernel/src/nv_ce_present_api.h)

Running a second Vulkan image or raw-buffer alias as an independent provider
readback is not yet a valid shortcut. Dedicated-image import compatibility
and exclusive queue-family ownership would need explicit handling. Parallel
provider readback and renderer sampling cannot both assume ownership.

## Fences, retirement and capture

At commit, export the producer reservation as a READ sync_file and retain
the source. Import it into a temporary Vulkan semaphore, wait before fragment
sampling and preserve the external queue-family acquire/release barriers.
The producer must publish its write fence before Wayland attach/commit.
Brook currently advertises no Wayland explicit-sync manager. Xwayland's
implicit-fence path or explicit-to-implicit conversion must be observed with
the pinned client, rather than inferred from kernel syncobj support.
[Provider](../tools/waylandd-pkg/waylandd.c)
[Renderer](../tools/vulkan-compositor-pkg/quad_pass.c)

PRESENTED records accepted presentation. SAFE records renderer read retirement.
Release requires producer completion and all renderer/readback consumers to
retire, including aliases sharing the same backing. Any readback extension
must add itself to that lifetime accounting. Resize, surface destruction,
fd closure and handle reuse must not invalidate an in-flight copy. Fence
failure, device loss or peer death leaves uncertainty sticky. The current
NVIDIA source peer has no proved drain recovery and must continue withholding
release in that case. [Ownership fixtures](../tools/waylandd-pkg/waylandd.c)

Desktop capture retains the completed-front readback and the protected-scene
withholding policy. A provider snapshot cannot silently replace the actual
displayed front or bypass capture exclusion. Client readback and final
scanout capture are different operations with different completion evidence.
[Compositor capture](../src/kernel/src/compositor.cpp)

## Evidence gates

1. The combined branch must build the NVIDIA/display/bridge-v3 Release kernel,
   both provider variants and the matched renderer/profile. Run kernel PRIME,
   quad and peer-retirement host fixtures and the offline QEMU AUTH negative
   gate. These establish integration and retained rejection/ownership rules.
2. An authorized RTX capability run must record the exact device, kernel,
   module, provider, renderer, Mesa ICD and profile hashes. Log the native
   WSI buffer's actual domain, tiling, size, stride and offset. Query the
   matching sampled external-image import properties. The existing
   `external_image_probe.c` supplies capability queries. The older
   `external_image_roundtrip.c` selects Intel hardware and is unsuitable
   unchanged as an NVIDIA proof.
3. A small NVIDIA-specific roundtrip should allocate the observed native
   image shape, render a deterministic changing pattern, export/import it
   across independent DRM/Vulkan contexts, sample it and read back pixels.
   Verify delayed producer completion and bounded repeat/close cases.
   Require actual VRAM placement for the native gate. GART and
   `NVK_DEBUG=gart` can serve as separately labelled diagnostics.
4. Implement the chosen bounded fallback/readback and fault/lifetime cases.
   Require deterministic fallback pixels when direct import is deliberately
   rejected, plus shape fallback, resize, alias close, producer failure and
   renderer loss. Qualify the new GPU readback on RTX before admitting VRAM.
5. Enable the exact combined profile and source marker for a mapped,
   serial-paired Xwayland role-4 window. Require advancing frames and an
   accepted direct offer for that incarnation. Record offers/refusals,
   producer waits, SAFE/PRESENTED, fallback bytes, pending ages, final-front
   capture and per-head CE/error counters. Run Blender and BG3 with matching
   scene, resolution, outputs, blur, clock policy and build, comparing source
   off/on. Run the corresponding Dell baseline using its own pinned driver.
   Count completed visible frames and latency, not only successful swaps.

The existing Venus headless DRI3 check reaches direct GLX with Zink, then
refuses cross-context host-blob PRIME swapchain buffers. It cannot resolve
RTX VRAM layout, Vulkan import or CE readback. Repeating that guest cannot
replace the device evidence above. No physical acceptance is claimed here.
[Xwayland profile](rtx-xwayland-glamor.md)

## Standalone NVIDIA roundtrip

Build `tools/vulkan-probe-pkg` and retain the tested Vulkan loader closure.
In the RTX desktop session use the same NVK ICD as the intended Xwayland and
Glass trial. Run the probe with any GART override cleared.

```sh
PROBES=$(nix-build tools/vulkan-probe-pkg --no-out-link)
env -u NVK_DEBUG VK_DRIVER_FILES="$NVK_ICD" \
    "$PROBES/bin/vulkan-nv-image-roundtrip"
```

The probe checks external support for a 127×65 linear BGRA image, allocates
device-local memory without requiring CPU visibility, and independently
checks GEM_INFO through renderD130. It requires the VRAM domain and verifies
the actual stride, offset, extent and untiled storage. A second Vulkan device
imports the dedicated image through DMA-BUF. The producer clears each image
on the GPU, exports its completion as a sync file, and the consumer waits on
that semaphore before sampling. A host buffer holds the sampled pixels for
comparison across three allocation and release cycles. The expected outcome
is three `NV_IMAGE_FRAME_PASS` lines followed by `NV_IMAGE_VRAM_PASS`.
Each frame reports whether its sync file was observed pending. This probe
does not force a delayed producer, exercise X11 presentation or qualify
waylandd's CPU fallback.

The host Lavapipe `--software-control` checks all 24,765 pixels and the three
color values through the same sampling shader in a single software device.
The default path correctly rejects the software ICD. Only the RTX run can
establish DMA-BUF import, sync file and placement behavior on NVK.

The combined branch preserves the fixed fd table, io_uring ENOSYS behavior,
AQ BAR1 and display-ring implementation. AC and io_uring ancestry are
excluded. No broad predecessor merge or tiled admission is required to
prepare the narrowly scoped next evidence.
