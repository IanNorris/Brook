# Opt-in Xwayland glamor

Build the overlay in the integrated RTX desktop checkout. Use the deployed
desktop profile as its base, including the existing game and audio packages.
Pass the same NVK ICD as the matched control to keep the AQ large-page variant
fixed across the comparison.

```sh
nix-build nix/rtx-desktop-xwayland.nix --argstr base "$BASE_PROFILE" \
  --argstr nvkIcd "$NVK_ICD"
```

Omit `nvkIcd` to use the profile's pinned Mesa ICD. The option applies to
both Xwayland and the probe wrapper. Build an unsigned profile plan with
`scripts/make_usb_profile_plan.py --unsigned` using the current SSD inventory,
selection and next sequence. The operator signs and stages it. Keep the
matched boot set's firmware and display settings, including `--nv-display
--nv-gsp --nv-drm --waylandd-nv-dmabuf`, and use the profile's `waylandd`
instead of a separate `--waylandd` override. Keep `--nv-glass-icd` and
`--steam-vk-icd` on the same ICD for a gameplay comparison.

The NVIDIA overlay waits up to five seconds for renderD130, then selects
software GLX if the node is unavailable. With the profile marker and the
importer enabled, waylandd sends the device identity from its open import fd
only to owned Xwayland. Native Wayland clients keep the existing feedback.
The Intel and virtio backends keep their existing feedback and Intel's tiled
formats.

Inside a booted RTX session, use these probes as the desktop user.

```sh
export DISPLAY=:0
/nix/profile/bin/xdpyinfo -queryExtensions
/nix/profile/bin/brook-run env -u MESA_VK_WSI_DEBUG DISPLAY=:0 \
  /nix/profile/bin/brook-vulkan-run vkcube --wsi xcb --c 120
/nix/profile/bin/brook-run env -u LIBGL_ALWAYS_SOFTWARE DISPLAY=:0 \
  MESA_LOADER_DRIVER_OVERRIDE=zink /nix/profile/bin/brook-vulkan-run glxinfo -B
/nix/profile/bin/brook-run env -u LIBGL_ALWAYS_SOFTWARE DISPLAY=:0 \
  MESA_LOADER_DRIVER_OVERRIDE=zink timeout 12 stdbuf -oL \
  /nix/profile/bin/brook-vulkan-run glxgears -info
```

Confirm DRI3 and Present, a direct Zink GLX context backed by the RTX 2080,
and visible frames from both probes. Check that the Wayland importer accepts
the actual fourcc, modifier and placement. It currently supports pitch-linear
GART buffers. It waits for producer completion via GEM_CPU_PREP, and an
uncertain wait withholds buffer release. waylandd does not advertise the
Wayland syncobj protocol. Keep its implicit fence check active for all
NVIDIA DMA-BUF commits.

The render node and X extensions are startup checks. Establish the buffer
path separately. On a build with the Glass DMA-BUF source path, its import
and release counters should advance for an actual X11 window while snapshots
do not. Check rendering, move/resize and close on both heads, plus a capture
with the window visible. Watch for fence timeouts, import refusals and stale
frames. Confirm the software Xwayland profile still opens X11 windows.

Use the same boot options, game graphics settings, resolution, save, camera
position and warm-up on control and candidate. For Blender, open the same
local scene in X11 and time the same viewport orbit on each profile. Record
the GL renderer. For native BG3 use Vulkan and force SDL to X11 in the
candidate to exercise XCB WSI. Record a separate Wayland control and confirm
the actual backend from its logs. Compare median and p95 frame times over the
same scene and interval and collect the display and producer-fence counters
alongside each result.

For headless QEMU, build the overlay with `--argstr driver virtio` and include
the virtio GPU driver in the boot set. Run `scripts/test_rtx_xwayland_qemu.py`
with a Venus-capable QEMU and its host EGL/Vulkan libraries. Xwayland exposes
DRI3 and Present, and the GLX context reports Zink over Venus. Presentation
currently fails because Brook’s virtio PRIME path refuses cross-context
imports of Venus host blobs. The restriction protects resource and fence
lifetime. Passing the graphics gate requires a separately verified sharing
path or a guest backend that can deliver supported DMA-BUFs.

## Comparing Present completion on software and DRI3

Keep the same boot and Xwayland profile for the software ICD A/B. Point the
game's ICD override at the corresponding manifest, keep
`MESA_VK_WSI_DEBUG=sw,noshm`, and run
`vulkan-wsi-probe --present-wait` before starting GK2. That mode uses
PutImage directly, so X Present events are absent by design. A successful
geometry reply after the draw can retire its Vulkan present ID. The GK2
thread capture identifies a wait in its WSI thread. It does not identify a
call to `vkWaitForPresentKHR`.

Then run the same probe without `MESA_VK_WSI_DEBUG` on the glamor
profile. Check DRI3/Present, pixel readback, present IDs across reuse, and
the waylandd DMA-BUF admission log. On BG3 record presents per second and
the WSI queue's poll/writev counters at the same resolution. A DRI3
extension listing by itself only demonstrates startup.

See the [Mesa software Present candidate](../tools/mesa-venus-brook-pkg/README.md)
for the isolated NVK build and probe details.
