# Opt-in Xwayland glamor

Build the profile from the selected desktop or games profile in the checkout
that combines this branch with the RTX PRIME and Wayland DMA-BUF changes.

```sh
nix-build nix/rtx-desktop-xwayland.nix --argstr base "$BASE_PROFILE"
```

Prepare the signed profile plan from the current SSD inventory and launcher
list with `scripts/make_usb_profile_plan.py --unsigned`. The profile changes
`bin/Xwayland` and `bin/waylandd`. Install it with the matching RTX boot set,
built with `--nv-gsp --nv-drm --waylandd-nv-dmabuf`, the validated firmware
options for that machine, and the usual operator and update keys. Restart the
session to load the new Xwayland server.

The profile uses renderD130 and the NVIDIA ICD by default. The opt-in
waylandd feedback advertises that node to its owned Xwayland client only.
Native Wayland clients still see the NVIDIA importer’s existing device
announcement. If the render node takes more than five seconds to appear,
Xwayland starts in software GLX mode and logs the reason.

Inside a booted RTX session, use these probes as the desktop user.

```sh
export DISPLAY=:0
/nix/profile/bin/xdpyinfo -queryExtensions
/nix/profile/bin/brook-run env -u MESA_VK_WSI_DEBUG DISPLAY=:0 \
  /nix/profile/bin/brook-vulkan-run vkcube --wsi xcb --c 120
/nix/profile/bin/brook-run env -u LIBGL_ALWAYS_SOFTWARE DISPLAY=:0 \
  MESA_LOADER_DRIVER_OVERRIDE=zink /nix/profile/bin/brook-vulkan-run glxinfo -B
/nix/profile/bin/brook-run env -u LIBGL_ALWAYS_SOFTWARE DISPLAY=:0 \
  MESA_LOADER_DRIVER_OVERRIDE=zink /nix/profile/bin/brook-vulkan-run glxgears -info
```

Check for DRI3 and Present, the expected GPU and successful frame presentation.
Check the compositor log for accepted DMA-BUFs and any GART/layout or fence
refusals. The RTX importer admits CPU-readable linear GART buffers.
The Xwayland allocation and fence path still needs physical validation.

For headless QEMU, build the overlay with `--argstr driver virtio` and include
the virtio GPU driver in the boot set. Run `scripts/test_rtx_xwayland_qemu.py`
with a Venus-capable QEMU and its host EGL/Vulkan libraries. Xwayland exposes
DRI3 and Present, and the GLX context reports Zink over Venus. Presentation
currently fails because Brook’s virtio PRIME path refuses cross-context
imports of Venus host blobs. The restriction protects resource and fence
lifetime. Passing the graphics gate requires a separately verified sharing
path or a guest backend that can deliver supported DMA-BUFs.
