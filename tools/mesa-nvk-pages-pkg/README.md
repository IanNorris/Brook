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

## BG3 constant-buffer A/B

Use this same trial ICD for both runs with identical graphics settings and
`NVK_BROOK_LARGE_VA=1` on the 2 MiB kernel trial. Start a fresh BG3 process
for each run. Use `NVK_BROOK_NO_BINDLESS_CBUF=0` for the control and
`NVK_BROOK_NO_BINDLESS_CBUF=1` for the experiment. The switch defaults to
off and participates in NVK's shader and pipeline cache identity. Warm
each mode's cache before measuring the same scene.

In the experimental mode, NVK stops promoting descriptor-backed UBO
loads to indirect constant-buffer binds. It reads these descriptors
from the shader in the ordinary address format. This preserves late
descriptor updates and removes the synchronous MME fetch. Bindings whose
address NVK already knows during command recording, such as dynamic UBO
bindings, can still be emitted directly. Switching the descriptor format
alone would leave the Turing MME's synchronous read in place.

Compare long GPU jobs per frame, frame pacing and presents/s. Capture a
short EXEC sample with each mode to verify the indirect binds disappear
and compare total graphics work.

## BG3 mappable-VRAM A/B

`NVK_BROOK_MAPPABLE_VRAM` controls the discrete GPU's
`DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` type. The private visible-free
GETPARAM distinguishes Brook's BAR capacity report from other kernels'
reports. A successful query returning zero free bytes still identifies the
capability.

| Mode | Brook with BAR size zero | Brook with a nonzero BAR size |
| --- | --- | --- |
| `auto` (default) | VRAM and system heaps, two types | Separate BAR heap, three types |
| `on` | Two heaps, three types, with the mappable type on VRAM | Separate BAR heap, three types |
| `off` | VRAM and system heaps, two types | VRAM and system heaps, two types |

With an unsupported private query, `auto` preserves stock classification.
Tegra keeps its two device-local system-memory types. The fixture above
compiles and tests the patched heap and type initialization, including
BAR capacity equal to VRAM, an exhausted BAR pool, and pre-Maxwell GPUs.

The pinned Mesa source builds buffer, image and generated-command type
masks from `mem_type_count`. Image and imported-memory restrictions filter
by flags. Device allocation resolves the selected type index into that
type's heap and flags. The memory budget enumerates the heaps that were
created. Common WSI iterates `memoryTypeCount` and filters each candidate
by its flags. The system type moves from index 2 to 1 and the system heap
moves from index 2 to 1 only when a separate BAR heap was present.

This flag changes Vulkan's public types. NVK's direct allocations still
reach Nouveau's kernel memory interface:

- The sampled-image and sampler descriptor tables, host-updated descriptor
  sets, event heap, zero page, mapped command-pool BOs and indirect execution
  sets request local mappable allocations. Brook's legacy BAR-zero policy
  can still place them in GART. Relevant source includes
  `nvk_descriptor_table.c:71–73`, `nvk_descriptor_set.c:741–744`,
  `nvk_device.c:179–181,252–255`, `nvk_cmd_pool.c:24–30` and
  `nvk_indirect_execution_set.c:311–313`.
- The queue push stream, upload staging stream and query results request
  GART explicitly, in `nvk_mem_stream.c:32–35` and `nvk_query_pool.c:109–113`.
  The shader heap uses CPU mappings only with a fully visible BAR and
  otherwise uses the upload path (`nvk_device.c:242–248`). The legacy QMD
  heap is mappable on pre-Maxwell-B devices (`nvk_device.c:259–264`).

For the int29o daily A/B, extract the bundle under `/data/home/aq-mvram`,
verify `SHA256SUMS`, and set `VK_DRIVER_FILES` to that folder's
`nouveau_icd.x86_64.json`. Hold `NVK_BROOK_LARGE_VA`,
`NVK_BROOK_NO_BINDLESS_CBUF`, graphics settings and the scene fixed.

1. Start a fresh BG3 process with `NVK_BROOK_MAPPABLE_VRAM=on`. Measure frame rate and take an EXEC capture in the same scene.
2. Repeat with `NVK_BROOK_MAPPABLE_VRAM=off`. Compare vertex and constant residency and frame rate, or record the Vulkan error if the application requires the removed type.
