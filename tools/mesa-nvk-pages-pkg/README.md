# NVK trial memory reporting

This optional package uses the repository's pinned Mesa 26.0.6 and adds
`brook-memory-budget.patch` alongside the existing large-VA patch. Stock
runtime graphics remain unchanged. The source audited for this change is
`/nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source`.

NVK reads its general VRAM heap size from NVIF `ram_user`. Physical
`ram_size` and GETPARAM `FB_SIZE` remain the card's physical capacity.
Brook publishes its general allocation pool through `ram_user` and the
separate CPU-visible pool through `bar_size`. Kernel-internal arenas are
excluded from those capacities before publication. General used/free
values include allocations retained after uncertain teardown.

Stock Mesa discovers GETPARAM_VRAM_USED support by testing whether usage
is nonzero. Its winsys also asserts that a successful query is nonzero.
The trial patch uses UINT64_MAX only for query failure, preserving truthful
zero usage. Successful support discovery remains valid on an empty heap.
A later query failure produces a conservative zero available estimate.

The optional private GETPARAM `0x42524f4f4b000001` returns free bytes in
Brook's separate BAR pool. Unsupported kernels return an ioctl error and
retain stock BAR budgeting. On support, NVK creates a separate BAR heap,
even when BAR capacity is at least general capacity, and queries its free
bytes independently. The kernel rejects inconsistent snapshots where free
BAR bytes exceed BAR capacity. The patch clamps the driver-side result to
the published BAR size.

For each heap, NVK keeps its existing budget formula

```
heapUsage  = this NVK physical-device object's requested-heap allocations
heapBudget = floor_MiB(0.9 * min(available + heapUsage, heapSize))
```

The existing process accounting excludes some driver-internal allocations
and counts an allocation against the requested Vulkan memory type even if
the kernel initially places it in GART. It is an estimate, not a physical
residency ledger. Multiple separately created Vulkan physical-device
objects do not become a single kernel process account.

Stock NVK with corrected Brook GETPARAM sees changing general availability
when support is discovered with nonzero initial usage. Its BAR budget
remains static and empty initial usage disables dynamic general reporting.
The opt-in trial ICD closes those two reporting gaps. The existing 90%
rounding can return a zero budget under extreme pressure, including a
sub-MiB BAR budget. This patch does not change that upstream formula.

Brook's BO policy tries VRAM and then GART for an allocation requesting
both domains, except CPU-visible allocations remain in their admitted
visible pool. It has no live eviction/migration engine. A resident BO does
not move merely because its budget changes. If general allocation cannot
find the required extent and fallback is permitted, new BOs can start in
GART. Fragmentation and contiguous system-page allocation can still cause
ENOMEM below a byte budget. Host tests verify these allocation decisions.

The live `nv-gsp vm heap` diagnostic separates global allocator residency
from BO-owner charges. Original-owner PID and file identity survive PRIME
export, cross-file imports and owner close while references remain. Imports
do not double charge. Failed checked teardown retains the original charge
and marks it quarantined. Per-owner BO bytes use GEM sizes. Global allocator
usage additionally includes granule rounding, VMA-only retained backing and
internal leases. Cumulative backing allocation failures survive owner exit.
Structured rows are paged, with total count and a distinct owner identity
for each render file opened by a PID.

## Optional compression gate

`--arg compression true` adds `brook-compression.patch` through a separate
override, so the main patch list is unchanged. NVK 26.0.6 enables Turing
colour/Z compression only for nouveau uAPI 1.4.2 or later; Brook reports
1.4.0 because 1.4.1 also enables NVK's transfer queue. The patch also
accepts the private GETPARAM `0x42524f4f4b000002`, which a Brook kernel
answers with 1 only when `nv-drm-compression` was admitted. Linux and older
Brook kernels reject the parameter, leaving the stock gate. Setting
`NVK_BROOK_NO_COMPRESSION=1` turns compression off for one process, for A/B
runs on the same ICD.

## Verification

`test_nv_memory_accounting` exercises truthful zero queries, unsupported
queries, allocation granules, closed-but-mapped handles, export/import
ownership, detached owners, teardown quarantine, copyout rollback,
ENOMEM accounting and VRAM-to-GART initial placement. It runs with the
existing DRM-core host tests and never opens a render node.

The source fixture applies the actual patch to the pinned Mesa source,
extracts its winsys query and NVK budget functions, compiles them, and runs
deterministic ioctl fixtures for zero, failure, split-pool pressure,
clamping and the stock BAR fallback. It validates the calculation and query
contract independently of a device.

```sh
python3 tools/mesa-nvk-pages-pkg/test-memory-budget.py \
  /nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source
nix-build tools/mesa-nvk-pages-pkg --cores 4 --max-jobs 1 --no-out-link
```

Physical acceptance still requires comparing Vulkan memory properties and
budget samples with `nv-gsp vm heap` while allocating and releasing known
general and BAR buffers. A controlled producer/export/import sequence
should retain usage until the final reference. This build and its host
fixtures do not establish physical allocation success or game performance.
