# TU104 GART L2 trial

The default TU104 VM_BIND path uses 4 KiB SYS_COH leaves, VOL=1, PRIV=0 and
RO=0. Kind is taken from the binding, usually 0 for linear buffers. In the
version-2 PTE the default control bits are 0x0d. Clearing VOL at bit 3 leaves
0x05. NVIDIA documents VOL as a bypass of GPU L2 for system memory. Nouveau
also sets VOL by default on NVKM_MEM_TARGET_HOST and uses the GP100 validator
on TU102. [NVIDIA MMU format](https://nvidia.github.io/open-gpu-doc/pascal/gp100-mmu-format.pdf)
· [nouveau GP100 PTE](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmmgp100.c#L394)
· [nouveau TU102](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nvkm/subdev/mmu/vmmtu102.c#L49)

SYS_COH permits PCIe transactions to see CPU cache data. The discrete GPU's
cache can still hold stale copies of CPU-backed memory. NVIDIA's UVM separates
GPU cacheability from the aperture. RM uses SYS_COH as the ordinary discrete
system-memory aperture and treats GPU snooping separately on fully coherent
platforms. Its clean sysmem invalidate and dirty writeback are distinct
operations. [NVIDIA UVM PTE flags](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/uvm_mmu.h)
· [NVIDIA RM aperture selection](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/src/nvidia/src/kernel/rmapi/nv_gpu_ops.c)
· [NVIDIA RM cache operations](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/src/nvidia/src/kernel/gpu/mem_sys/arch/maxwell/kern_mem_sys_gm200.c)

Pinned Mesa 26.0.6 describes CPU-cache snooping in
`src/nouveau/vulkan/nvk_physical_device.c:1564–1573`. Its dependency code
invalidates engine texture and shader caches in
`src/nouveau/vulkan/nvk_cmd_buffer.c:684–730`. For MME-data dependencies on
Turing it emits SET_REFERENCE and MME_DMA_SYSMEMBAR at lines 732–747. These
methods apply to the selected Vulkan dependencies. Command submission in
`src/nouveau/vulkan/nvk_queue.c` does not prepend a generic L2 sysmem
invalidate. This experiment leaves those NVK barriers in place.

The experimental `--nv-drm-gart-l2cache` builder option writes
`/etc/nv-drm-gart-l2cache`. It clears VOL only for renderD130 VM_BIND sysmem
leaves. The kernel's FIFO, control pushes, semaphore, GSP and display paths
keep their existing mappings. The change retains SYS_COH. It does not rely
on application-specific cache methods.

- After CPU and job dependency ordering, EXEC queues a PBDMA sysmem L2
  invalidate before the user pushes. Their FIFO entries use SYNC_WAIT so
  PBDMA cannot prefetch the commands before the invalidate acknowledges.
- After the user pushes, the kernel waits for the last target engine, writes
  back dirty L2 lines and issues a system memory barrier before releasing the
  job semaphore. Switching between GR and GRCE already drains the old engine.
  Cache maintenance uses C36F host methods on the existing USER channel.
  [TU104 PBDMA ordering](https://github.com/NVIDIA/open-gpu-doc/blob/master/manuals/turing/tu104/dev_pbdma.ref.txt)
  · [TU104 GR engine switches](https://github.com/NVIDIA/open-gpu-doc/blob/master/manuals/turing/tu104/dev_ram.ref.txt)
  · [C36F methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/host/clc36f.h)
- UNMAP drains submitted work so the fence proves writeback before backing
  is released. A failed channel close or an unreached writeback fence poisons
  only that file's VAS and retains its BO backing until reboot. Clean lines
  from an earlier allocation are removed before the next cached EXEC.

The opcode is a global GPU cache operation. The added ordering and dirty
writeback can cost time on jobs unrelated to sysmem sampling. Measure total
queue and frame time in addition to time within each draw.

## Attended RTX trial

Build the control and candidate from this same branch and vary only
`--nv-drm-gart-l2cache`. Use the same ICD, display settings and BAR pool
settings for both. Start with the BAR pool disabled so GART residency is
unambiguous. Verify the kernel logs the cache mode only on the candidate.

1. Run `vulkan-bar1-roundtrip --gart-coherence` on both sets. It checks
   256 alternating 256 KiB Vulkan transfers using two persistently mapped
   non-local coherent memory allocations. CPU updates the same source lines
   between submits and verifies every GPU-written word after the fence.
2. Run the placement probe's `--instance-stream` and matrix arms with
   the same arguments as the earlier RTX run. Compare the 500/5000 vertex
   cases, the VRAM control, draw-only GPU timing and wall time.
3. Run BG3 at the same save, viewpoint, preset and resolution. Collect
   timeline and GPU job time, exec dump residency and the kernel log.
   Track display health and channel faults throughout. A data mismatch,
   channel fault or missing completion invalidates the performance sample.

The host fixtures check leaf bits, packet order, 32-bit completion wrap,
and synchronous and asynchronous UNMAP while jobs are active. Lavapipe's
`--allow-shared-heap --gart-coherence` serves as a software control for the
test program. The software tests cannot exercise TU104 cache hardware.
