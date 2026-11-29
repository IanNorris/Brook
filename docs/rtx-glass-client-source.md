# Fenced NVIDIA client sources for Glass

This opt-in graft lets Glass sample a supported NVIDIA client DMA-BUF
without waylandd first copying its pixels into a VFB. It covers native
Wayland toplevels and mapped, serial-paired rootless Xwayland windows.
The Xwayland DRI3/Zink profile is a separate integration prerequisite.

The branch starts at vgla4 `ced8b85c`. It reuses AB's changed-pixel upload
commit `6eae509d` and the direct-client source portions of `d153760b`.
The existing AQ BAR1 aperture, display rings, capture path, fixed descriptor
table and io_uring ENOSYS behavior are preserved.

## Build and selection

Rebuild waylandd and the Vulkan compositor from this checkout. Add
`--nv-glass-source` to the established RTX builder invocation which already
uses `--nv-glass`, its pinned ICD, `--waylandd-nv-dmabuf` and the new
`--waylandd` package. The explicit source option adds
`/etc/waylandd-nv-glass-source` and records `direct_source` in the manifest.
The provider and boot renderer use `/tmp/brook-nv-glass-source.sock`.
The existing `/etc/waylandd-nv-no-layer` marker disables the older layer
mechanism. Omitting the source option retains the previous VFB ingest path.

The kernel authenticates the server socket against the exact current
NVIDIA boot-renderer incarnation. The renderer still validates each offer
against the owning Wayland provider and window incarnation.

## Synchronization and limits

Admission remains limited to CPU-mappable LINEAR GART XR24/AR24 buffers.
GEM_INFO must confirm untiled storage and the declared layout must fit the
allocation. An implicit modifier is normalized only after that validation.
VRAM, NVIDIA tiled modifiers and invalid layouts remain rejected.

The provider exports the committed buffer's implicit writer reservation as
a READ sync_file. Glass imports that fd as a temporary Vulkan semaphore
and waits before fragment sampling. It acquires and releases external
queue-family ownership for each sampled source. This does not add a
Wayland explicit-sync protocol or claim support for Xwayland explicit sync.

PRESENTED reports a first accepted presentation. SAFE reports that the
renderer has finished using the source. The provider retains the buffer
until the renderer and producer are both safe, including when another
wl_buffer resource names the same backing. Unsupported scene shapes and
rejected imports use the fenced CPU snapshot fallback. A failed producer
fence or lost renderer leaves uncertainty sticky and withholds release.
Automatic NVIDIA peer-drain recovery remains outside this graft.

Capture retains vgla4's completed-front readback and existing policy which
withholds protected-scene Glass captures. This change does not introduce
AB's expanded BAR1 or per-slot capture metadata.

## Verification

Run the two provider variants and renderer package through the pinned Nix
builds. The direct test variant uses mocked GPU ioctls and real local
Wayland and seqpacket events. It does not access a render device.

```sh
nix-build tools/waylandd-pkg --no-out-link
nix-build tools/waylandd-pkg --arg enableVulkanCompositor true --no-out-link
nix-build tools/vulkan-compositor-pkg --no-out-link
```

The direct variant checks shared-backing lifetime, producer waiting after
SAFE, lost-peer release withholding, and NVIDIA rootless Xwayland offers.
The rootless fixture also checks native resize and serial-mismatch fallback.
The existing NVIDIA importer test covers VRAM, tiled kind, tile-mode,
block-linear modifier, allocation extent and import failures.

Release verification uses NVIDIA GSP/display and bridge v3, with legacy
outbound debug disabled. The focused kernel host targets are
`test_nv_drm_core`, `test_gpu_window_quad` and
`test_gpu_window_peer_retirement`. Package builds compile the renderer and
run the pure host geometry, upload damage, import-cache and ownership tests.
They do not establish physical NVK Vulkan import support or performance.

The small headless authentication regression runs the exact Release kernel
with a static UID1000 probe, 1 GiB RAM, no NIC and no bridge connection.
It verifies malformed descriptors, regular files and ordinary connected
seqpacket peers cannot authenticate as the NVIDIA renderer. It refuses to
start while another QEMU or VMware guest is active. After checking host
resources, `--allow-concurrent-qemu` permits the bounded 1 GiB gate beside
another QEMU and records the overlap. VMware remains excluded.

```sh
nix-shell --run 'python3 scripts/test_nv_source_auth_qemu.py --build build/release --output build/proof/qemu-auth'
```

The build directory must contain the matching kernel and a built bootloader.
This negative gate does not exercise an attached NVIDIA renderer or actual
DMA-BUF sampling.

For physical qualification, pair the same application, Mesa ICD, geometry,
outputs, blur and clock policy with the source option off and on. Require
advancing client frames, `DESKTOP_RENDERER_DIRECT_WINDOW` for the selected
incarnation, growing direct layers and skipped bytes, and corresponding
presentation counters. Collect Wayland offers, SAFE/PRESENTED, readback
bytes, pending ages and channel refusals alongside Glass timing and per-head
CE/error counters. Exercise resize, overlap, close/reopen and clean renderer
shutdown. LINEAR VRAM allocation by Xwayland is still an admission failure.

The retained build evidence is in `build/proof` in the isolated source-graft
worktree. This is an implementation and host/release checkpoint. Actual
RTX allocation, DRI3 presentation and matched Blender/BG3 performance need
the combined AU profile and separately authorized physical acceptance.
