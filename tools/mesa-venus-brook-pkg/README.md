# Mesa X11 software Present candidate

Build the isolated Venus package with
`nix-build tools/mesa-venus-brook-pkg --no-out-link --cores 4`.
It uses the repository's Mesa pin and does not replace the default driver.
Pass `--arg lavapipe true` for the local software pixel control.

The software X11 WSI path selected by `MESA_VK_WSI_DEBUG=sw,noshm`
sends PutImage requests directly to the window. It does not submit an X
Present request. Mesa 26.0.6 returns the image to the acquire queue without
advancing its Vulkan present ID, so a client waiting for that ID can stall
while the image itself is already visible.

The patch batches checked draws with one following GetGeometry reply. The
reply orders server processing after the last draw and the checked cookies
retain any draw errors. Successful frames advance the ID before returning
the image for reuse. DRI3 and software pixmap Present still use their own
CompleteNotify and IdleNotify paths. The wait path also returns Vulkan's
timeout result for a timed-out condition variable.

For RTX, build the corresponding NVK ICD and substitute its manifest in
the existing test launch. The packaging option `--arg largeVa false`
isolates the software Present change from the separate large-VA trial.

```sh
nix-build tools/mesa-nvk-pages-pkg --arg largeVa false -o build/nvk-present
```

Use `tools/vulkan-probe-pkg` to test the exact ICD. Run
`vulkan-wsi-probe --present-wait` on X11, first with the forced software
path and then through DRI3 without `MESA_VK_WSI_DEBUG`. It checks eight
different IDs through image reuse and tests finite and zero-time waits.
`--present-wait-lost-window` destroys the X window before the first
present and checks the resulting error. Keep an external process deadline.
Lavapipe 26.0.6 supports the pixel control and does not advertise
`VK_KHR_present_wait` by default.

Run `scripts/test_xwayland_present_qemu.py --help` for the separate
Xwayland software-pixmap protocol probe. The probe waits on libxcb's
special-event queue and also exercises poll, verifies CompleteNotify and
IdleNotify serials and pixmaps, and resubmits a released pixmap.
