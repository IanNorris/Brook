# RTX task capacity and refusal telemetry

Authenticated v3 sessions get a `task_ids` object in `bridge stats`.
The same aggregate is available on the existing authenticated read-only
session. Legacy `process_count` and `running_process_count` retain
their registry meanings.

- `capacity` is 1,023 usable numeric task IDs. PID 0 is reserved, so
  the 1,024-entry table has one more entry than usable IDs.
- `occupied` includes every allocated ID until release. It is exactly
  `unpublished + live + terminated_retained`. `unpublished` includes
  user and kernel tasks still being constructed. The pre-existing
  `pending_user_births` reports the user subset.
- `live` includes published processes and threads, including runnable,
  running, blocked and stopped tasks. `live_user` and `live_kernel`
  are its two components. Per-CPU PID-0 idle contexts are reported
  separately and do not consume IDs.
- `terminated_retained` includes stillborn tasks, waitable zombies,
  and terminated entries whose cleanup has not yet returned the ID.
  It can remain nonzero after they leave the scheduler registry.
- `peak_live` and `peak_occupied` are exact high-water marks since boot
  from birth and reservation transitions. The task-ID fields come from
  one PID-lock snapshot. Resource failure counters and the idle-context
  count are independently sampled.
- `allocation_refusals` counts global PID exhaustion, closed user
  birth admission, per-job limit and invalid job tag separately.
  `process_struct`, `kernel_stack` and `address_space` count those
  failed creation allocations. They do not count arbitrary setup
  failures such as file-descriptor copying, or exec replacement.
  A kernel stack allocation can fail at guarded virtual-address
  reservation, physical page allocation, or page-table mapping.

The saved Steam log shows glibc reporting EAGAIN from `pthread_create`
during a prior steamwebhelper loop with about 734–789 live tasks.
The clone path returns the same ENOMEM for several creation failures.
The old census does not show occupied IDs or the allocator refusal cause,
so it cannot establish pool exhaustion. The signed `bcfaa4fea` trial
later ran Steam, Witcher 3 and L4D2 without reproducing that crash loop.

## What raising the capacity would change

The existing 10-bit PTE owner encoding and compile-time assertion cap
task IDs at 1,024 entries. Legacy kernel mappings, ordinary user mappings
and COW also reject out-of-range owners. The extended owner sidecar is a
host-only experiment, and its map paths admit user leaves only. A high
PID also owns a kernel stack mapped by the inline-owner kernel path,
so enabling that experiment alone would still leave thread construction
broken above the old cap.

The PMM owner lists and signal, scheduler, futex and diagnostic tables
also depend on this capacity. The RTX trial's EEVDF uses
59,504 bytes at 1,024 IDs against a fixed 65,536-byte scheduler policy
state. Its per-ID record and heap index together cost 58 bytes, so 2,048
would require 118,896 bytes and a matched rebuild of the scheduler
modules. The 32-byte signal-action table has 64 actions per ID, costing
another 2 MiB of static data for 1,024 more IDs.

The fatal fan-out and group-signal paths place a task-pointer array of
the full capacity on the stack while interrupts are disabled. A move to
2,048 doubles each such frame from 8 to 16 KiB. Those paths also scan the
registry, so growing the arrays does not address their IRQ-off latency.
An additional 1,024 live tasks would reserve and back up to 256 MiB of
kernel stacks, plus guard virtual pages, roughly 17.4 MiB of IA-32-build
Process structures and other lifetime state. Dynamic ID reservation
does not resolve the representation, policy ABI, IRQ stack, or
stack-allocation constraints on its own.

## Measurement and later A/B

1. On the owner-controlled RTX, keep the current software/profile set,
   sample authenticated `bridge stats` once per second through the
   reported browser/Steam mix, and correlate refusal deltas with CEF
   log timestamps, the boot ID, and existing cleanup/available-memory
   data. Drain apps and capture a final sample. A queue of terminated
   IDs that never returns is a cleanup problem. A growing stack-refusal
   count with no PID-exhaustion increase points elsewhere. Also
   distinguish job-budget denials from global exhaustion.
2. Start with the host PID and lifecycle tests and a disposable guest
   using the existing guarded task-budget controls. Verify exhaustion
   does not change reserved IDs, shutdown closes only user births,
   live and terminated counts recover after teardown, and unrelated
   foreground work stays responsive. The statistics run leaves the
   maximum unchanged.
3. If global exhaustion actually climbs, qualify a separate candidate
   after extending owner representations for both kernel and user maps,
   rebuilding matched policies, addressing large IRQ-stack snapshots,
   and measuring static/BSS, per-task memory and finalizer costs.
   Exercise owner IDs around 1023/1024, fork/COW, unmap, kernel stacks,
   cleanup, PID reuse, and plain plus bridge/NVIDIA kernels with stress.
   A/B the same workload against the measured baseline and compare
   failed clone counts, latency, high-water and memory consumption.
   Keep the default cap until those checks pass.
