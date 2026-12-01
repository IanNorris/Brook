# RTX 2080 BAR1 trial

The desktop set builder flag `--nv-drm-bar1-vram` enables the trial. Keep
the rest of the confirmed vgla3 recipe, including `--nv-display`,
`--nv-gsp`, `--nv-drm`, the existing store and GSP firmware settings, and
the same signed-set process. Use an unmodified vgla3 recipe as the control.
Disable `BROOK_VKTRACE_HIDE_BAR` for the trial, as it rewrites the reported
Vulkan memory types.

Early boot verifies the RTX 2080 PCI BARs and configures the identity and
kernel direct-map aliases as write-combining. The driver also requires a
working GSP BAR1 identity map, compatible display geometry, an RM client VRAM
region, and a CPU-to-PRAMIN write/read check. Those checks precede publication
of the heap. The six scanout slots stay below 206 MiB, the allocatable window
is [206, 254) MiB, and [254, 255) MiB contains a readback word reserved for
the driver. Display instmem starts at 255 MiB.

Visible allocations arrive in NVK as a separate 48 MiB device-local heap.
GEM and PRIME shared mappings pin the extent until the last VMA retires. An
NV EXEC drains CPU writes before a job reaches the poller, and the hardware
submit path reads BAR1 before publishing the ring. Display's raw CE and
scanout paths keep using their existing buffer types. In trial mode,
VRAM|MAPPABLE requests fail with ENOMEM if the pool is unavailable or cannot
satisfy the allocation. Ordinary device-local VRAM and explicit GART
requests use their existing allocators. With the flag absent, the boot log
identifies the vgla3 GART compatibility mode for A/B testing.

## Physical acceptance

1. Check the serial/lastlog lines for `NV BAR1: effective=WC`,
   `BAR1 admission layout=1 identity=1 client=1 write_read=1`, and
   `BAR1 host-visible 48 MiB, VRAM|MAPPABLE policy strict VRAM`.
   Confirm both heads still display and update.
2. Run `vulkaninfo` with the desktop's NVK ICD. Check for a device-local heap
   sized 50,331,648 bytes and a memory type on it with DEVICE_LOCAL,
   HOST_VISIBLE and HOST_COHERENT. Keep the main device-local and system
   heaps in the output.
3. Build `nix-build tools/vulkan-probe-pkg` and make its
   `vulkan-bar1-roundtrip` binary available with its closure on Brook. Run it
   with the same NVK ICD. It checks 256 KiB CPU-to-GPU and GPU-to-CPU on the
   exact 48 MiB heap. `--allow-shared-heap` is a separate lavapipe control.
4. Compare the same BG3 save, camera position, resolution, quality and
   presentation mode on the control and trial. Record at least 60 seconds
   of present rate, P-state and PCIe link after warm-up. Record NVK
   per-type bytes and any allocation failures as well, since a workload
   that needs more than 48 MiB may choose another memory type or fail.

A standard QEMU guest can check the disabled hardware path. It cannot
emulate the TU104 BAR1 translation, WC readback, or NVK's real VRAM heap.

## Fault-driven aperture on vgla3

Add `--nv-drm-bar1-aperture` alongside `--nv-drm-bar1-vram` to reserve a
1 GiB device-local, host-visible heap. It is CPU-accessible through the
original 48 MiB physical BAR1 client window. The last 64 KiB slot is
scratch for zeroing new VRAM allocations, leaving 767 slots for faults.
Both heads and the scanout layout retain vgla3's presentation path.
The smaller physical window can cause more CPU faults and slot
retargeting than the 192 MiB expanded-Glass window.

The boot log should report `BAR1 fault aperture 1024 MiB heap`. Use
`vulkaninfo` to confirm that heap, then run
`vulkan-bar1-roundtrip --oversubscribe` before benchmarking BG3. The
probe holds four 192 MiB persistent maps, checks data after eviction
and copies between host memory and VRAM. Inspect BAR1 status for
increasing revocations and zero quarantines. Omit the aperture flag to
select the fixed 48 MiB heap for a control.
