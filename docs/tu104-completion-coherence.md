# TU104 completion and coherency trial

## Plain MSI

NVIDIA RM uses a 32-bit write of zero to NV_PCFG + NV_XVE_CYA_2 for plain
MSI. The Turing NV_PCFG BAR0 base is 0x088000. Nouveau uses configuration
offset 0x704 through that mirror. Its interrupt handler masks delivery,
re-arms MSI, services the leaf, and re-enables delivery. Brook now uses
that order with a 32-bit write to BAR0 0x088704, and primes the register
during arming. The existing probe and MSI-X exclusion remain required.
[Open RM re-arm](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/nvidia/src/kernel/gpu/bif/arch/maxwell/kernel_bif_gm107.c#L124-L140) · [TU102 XVE register block](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/common/inc/swref/published/turing/tu102/dev_nv_xve.h#L25-L27) · [Nouveau PCI](https://github.com/torvalds/linux/blob/v6.14/drivers/gpu/drm/nouveau/nvkm/subdev/pci/gp100.c#L26-L35) · [Nouveau IRQ ordering](https://github.com/torvalds/linux/blob/v6.14/drivers/gpu/drm/nouveau/nvkm/core/intr.c)

With `nv-drm-completion-irq` enabled on an attended TU104 boot, use the
authenticated commands below. Leave the 1 ms hot poll fallback active.
Keep game and compositor settings fixed across both arms.

1. `bridge hardware nv-gsp gpu completion probe` must validate the GR
   non-stall vector. Record the baseline with
   `bridge hardware nv-gsp gpu completion status`.
2. `bridge hardware nv-gsp gpu completion arm-no-rearm` is the control.
   It primes the MSI latch once and omits per-interrupt re-arm. Submit
   paced render work. The missing-rearm hypothesis predicts
   `arm_handled` stalls at one while `arm_fence_pushes` advances and
   `leaf_pending` and `top_pending` read true. If only the leaf becomes
   pending, investigate the VFN gate. If neither becomes pending,
   investigate the submission path.
3. `bridge hardware nv-gsp gpu completion disarm`, then
   `bridge hardware nv-gsp gpu completion arm`. Repeat the same load.
   Require `arm_handled` and `msi_rearms` to advance under sustained
   work, with `unexpected` stable. For one fence at a time, expect
   `arm_handled` to track `arm_fence_pushes`. Bursts can coalesce.
4. Disarm and confirm the original polling path resumes. Compare fence
   wait time, watchdog count and visible output in both arms.

## GART and fence order

Cached EXEC already emits a WFI, dirty L2 writeback and SYS_MEMBAR before
the semaphore release. IRQ-enabled EXEC now also emits SYS_MEMBAR after
that release, before NON_STALL_INTERRUPT. The extra barrier orders the
semaphore value before the interrupt wakes the CPU poller. Kernel fence,
push and GPFIFO mappings stay volatile. Display inputs via PRIME and
other shareable or explicitly coherent GART BOs also get VOL=1. Private
BOs up to 64 KiB stay volatile as a guard for small control allocations.

The nouveau GEM ABI has no general CPU-poll usage bit. Larger private
CPU-polled allocations need an explicit coherent hint to qualify for
VOL=1 under this policy. Stock NVK does not use that hint on all discrete
allocations. Validate with the placement probe's GART-coherence mode,
readback, desktop capture and games. Retest the instance-stream arm to
check that the existing private data cache benefit survives.

## BAR1 and display

The private identity tree leaves the final 4 KiB unmapped. Only the
last large-page extent needs 4 KiB PTEs. Compare the map probes and the
static pool size on RTX. Existing low console and client window offsets
stay the same. Window LRU and RM-owned display/memory-clock work are
separate investigations.
