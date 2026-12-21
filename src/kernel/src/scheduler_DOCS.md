# Scheduler Documentation

## Overview

Brook's scheduler is preemptive with pluggable policy and SMP support. The
mechanism (context switch, per-CPU state, lock management) lives in
`scheduler.cpp`. The policy (queue management, priority, timeslice) is
abstracted behind the `SchedOps` vtable. The built-in default is round-robin
(`src/modules/sched_rr.cpp`); `sched_mlfq` registers the optional MLFQ policy
(`src/modules/sched_mlfq.cpp`). The separate `sched_policy.cpp` implementation
is not the active policy. See the current timing and scheduler audit
for clock dependencies, verified coverage and open safety gates.

## Files

| File | Lines | Purpose |
|------|-------|---------|
| `scheduler.h` | ~131 | Public scheduler API declarations |
| `scheduler.cpp` | ~1890 | Scheduler mechanism: context switch, per-CPU, locks |
| `sched_ops.h` | ~80 | SchedOps vtable interface (policy ABI) |
| `sched_policy.h` | ~108 | MLFQ policy declarations + SchedInfo/SchedProcess structs |
| `sched_policy.cpp` | ~146 | MLFQ policy implementation |

---

## Architecture

### Mechanism / Policy Separation

The kernel's scheduler mechanism handles:
- Per-CPU state tracking (current process, idle process, slice timing)
- Interrupt-safe locking (`SchedLock` — ticket lock with CLI/STI)
- Context switch orchestration (save/restore GPRs, FPU, CR3, FS base)
- Timed wakeups and blocked process management
- Process reaping (deferred until kernel stack is unused)

Policy modules implement the `SchedOps` vtable:
- `Init`, `InitProcess`, `Enqueue`, `Remove`, `PickNext`
- `TimesliceExpired`, `VoluntaryYield`, `Tick`, `Timeslice`, `ReadyCount`

Policies are registered via `SchedulerRegisterPolicy()` and can be switched
at runtime via `SchedulerSwitchPolicy()`.

### Per-CPU State

```
PerCpuSchedState {
    currentProcess    — Process running on this CPU
    idleProcess       — Per-CPU idle process (pid=0, halts)
    sliceStartTick    — When current timeslice started
    cpuEnv            — KernelCpuEnv for syscall stack updates
    pendingRequeue    — Set before context_switch, consumed after
    pendingRetire     — Terminated process to mark reapable after switch
}
```

Max CPUs: 64 (SCHED_MAX_CPUS).

### MLFQ Policy (Optional module)

4 priority levels:
| Level | Name | Timeslice |
|-------|------|-----------|
| 0 | Realtime | 5ms |
| 1 | High | 10ms |
| 2 | Normal (default) | 20ms |
| 3 | Low | 40ms |

- New processes start at Normal (2)
- Exhausting timeslice → demote (the module also demotes level 0)
- Voluntary yield/block → boost one level
- Anti-starvation boost every 1000ms → queued Normal/Low tasks to High (1)
- Per-level FIFO queues (doubly-linked for O(1) remove)

---

## Key Functions

### Lifecycle

| Function | Description |
|----------|-------------|
| `SchedulerInit()` | Initialize policy, create BSP idle process |
| `SchedulerInitApIdle(cpu)` | Create idle process for AP |
| `SchedulerStart()` | Pick first process, enter user mode (BSP) |
| `SchedulerStartAp()` | Wait for BSP, pick process, enter user mode (AP) |
| `SchedulerAddProcess(proc)` | Register with policy + pid lookup, enqueue |
| `SchedulerRemoveProcess(proc)` | Dequeue + remove from all-process list, free PID |

### Scheduling

| Function | Description |
|----------|-------------|
| `SchedulerTimerTick(allowPreempt)` | Timer ISR handler. BSP: wakeups, alarms, reap, policy tick. All CPUs: idle dispatch, timeslice preemption (user-mode only) |
| `SchedulerYield()` | Voluntary yield — pick next, switch |
| `SchedulerBlock(proc)` | Mark Blocked, remove from queue, yield. Consumes `syncGrantWakeup` (lock grant), else `pendingWakeup`, instead of sleeping |
| `SchedulerUnblock(proc)` | Mark Ready, insert into queue. Handles races with mid-context-switch processes |
| `SchedulerUnblockGrant(proc)` | KMutex/KRwLock/KSemaphore grant wake: like `SchedulerUnblock` but never sets or clears `pendingWakeup`; the granter has set `syncGrantWakeup` |
| `SchedulerStop(proc)` | Like Block but sets Stopped (for SIGTSTP) |
| `SchedulerSleepMs(ms)` | Set wakeup tick, block. Falls back to busy-spin pre-scheduler |
| `SchedulerExitCurrentProcess(status)` | Terminate, SIGCHLD to parent, reparent children, switch away. `[[noreturn]]` |
| `SchedulerKillThreadGroup(tgid, caller, status)` | Mark all threads in group as Terminated |

### Context Switch

| Function | Description |
|----------|-------------|
| `DoSwitch(old, new, requeueOld)` | Core switch: validate pointers, double-schedule detection, update per-CPU state, call `context_switch()` asm, drain post-switch |
| `DrainPostSwitch(cpu)` | Mark retired process reapable, re-enqueue old process. Called from all trampolines |
| `ProcessTrampoline()` | First entry to user mode (new process) |
| `ForkChildTrampoline()` | Fork child: restore all registers, RAX=0, IRETQ |
| `KernelThreadTrampoline()` | Ring-0 thread: read fn/arg from stack, call fn |

### Process Lookup

| Function | Description |
|----------|-------------|
| `ProcessCurrent()` | Fast path via `gs:184` (migration-safe). Fallback to per-CPU array |
| `ProcessFindByPid(pid)` | Linear scan of g_allProcesses under lock |
| `SchedulerFindTerminatedChild(parent, pid)` | For wait4 |
| `SchedulerFindStoppedChild(parent, pid)` | For WUNTRACED |
| `SchedulerFindProcessByBaseName(name)` | For shell `run-once` |

### PID Management

| Function | Description |
|----------|-------------|
| `SchedulerAllocPid()` | Pop from free stack or bump g_nextPid. Panics if exhausted |
| `SchedulerFreePid(pid)` | Push onto free stack |

### Policy Management

| Function | Description |
|----------|-------------|
| `SchedulerRegisterPolicy(ops)` | Validate callbacks/capacity, register under ready lock (max 8); reject conflicting names |
| `SchedulerSwitchPolicy(name)` | Rebuild under ready/all-process locks, preserve task priority, enqueue only off-CPU Ready tasks |
| `SchedulerPolicyName()` | Return current policy name |

---

## Locking Hierarchy

1. **g_pidLock** — PID allocation/freeing (leaf lock, very brief)
2. **g_readyLock** — Protects all policy module calls and ready queue
3. **g_allProcLock** — Protects g_allProcesses[] array

All three are interrupt-safe ticket locks (CLI on acquire, restore IF on release).

Under a hypervisor (CPUID.1:ECX[31]) they are claimed unfairly: a CAS on the
ticket counters that succeeds only when no ticket is outstanding, with a FIFO
fallback after 65,536 failed checks (`sched_lock_claim.h`). This avoids handing
the lock to a descheduled vCPU. Bare metal keeps FIFO tickets; `sched lock-mode`
switches at runtime. Idle timer ticks skip the ready lock while the lock-free
ready hint is zero (`sched idle-skip`). Kernel-region entry and leave take no lock
(`kernel_region.h`, store-then-load pair with `SchedulerMarkTerminated`). `sched lock-stats` reports hold, wait
and handoff histograms and per-site totals. Its histogram has no low ceiling:
bucket b starts at 2^(b+6) TSC cycles and the last bucket (about 8 ms at 4 GHz)
is open, and the max fields are unclamped. See the convoy note.

**Stall watchdog** (`sched_watchdog.{h,cpp}`, on from late boot since T31,
`SchedWatchdogBootStart`): `sched watchdog
on|off|reset|status|dump|threshold <ms>`. Each CPU stamps progress at every task
switch, idle entry/exit, and timer ticks that interrupt user mode or the idle
wait. Other CPUs' timer ticks (every 5 ms) record a CPU that has gone longer
than the threshold (default 100 ms) without progress, once per episode, and
send it an NMI that captures RIP, RFLAGS.IF and a short same-page RBP chain;
without the NMI the last timer-interrupted RIP stands in. `dump` lists up to 64
events with task, duration (open while still stuck), the detector's own tick
gap (large on every CPU at once: firmware or a global stall) and whether a
scheduler lock had a ticket outstanding. Each event also writes
`SCHED_WATCHDOG stall ...` and, when the CPU next schedules,
`SCHED_WATCHDOG end ... duration_ms rip stack` through the lock-free serial
tail, so lastlog keeps non-fatal stalls on disk. A stall still open after 1 s
also writes `SCHED_WATCHDOG long ...` (the NMI RIP/stack, since `end` never
comes in a hang) and one `SCHED_WATCHDOG cpu` line per CPU, and asks lastlog
to write at once.

*Stall record* (`stall_record.{h,cpp}`, `stall_record_model.h`): 256 KiB of RAM
4 MiB below the top of memory, reserved by the PMM before high memory is
published and read back right after `VmmInit`. Once a second a timer tick
writes the event ring, per-CPU progress/tick RIP/task and the serial tail into
one of two alternating checksummed slots (cache lines flushed to DRAM). A warm
reset keeps it; the next boot copies the newest valid slot, logs
`stall-record: previous boot record found`, adds it to lastlog
(`== previous boot stall record ==`) and serves `sched watchdog previous
[tail]`. Proven across a QEMU reset; on the RTX it did **not** survive a
checked restart (FADT reset = CF9 0x6 hard reset, ~29 s of POST; T31, 17 Dec),
so there the lastlog lines above are the persistent copy. (The panic journal
is AHCI-only and the RTX boots from USB.)

*Hard stall* (`sched watchdog hard <ms> [record|panic|reset]`, default 10 s,
reset): an open event that reaches the hard threshold halts every other CPU
through the panic NMI path (live RIP/RSP/RBP, stacks walked while parked),
writes the record, then resets (or panics, or with `record` only writes it).
It acts 3 s after first seeing the threshold (`hard pending` line, per-CPU
lines, lastlog flush) so the disk copy is current, and re-arms if the stall
ends in that window.
One escalation per boot. A whole-machine stall with no CPU taking timer ticks
is not detected here. `test-stall <ms>` holds the bridge CPU with interrupts
off (refused at or near an armed reset threshold); QEMU fw_cfg
`opt/brook/sched-watchdog-test=hard` runs the full escalation once.

**Lock ordering:** Code that needs both `g_readyLock` and `g_allProcLock` must
acquire `g_readyLock` first (see `SchedulerSwitchPolicy`). However, most paths
acquire them independently. `ReapTerminated` drops `g_allProcLock` before calling
`ProcessDestroy` (which calls `SchedulerRemoveProcess` → `g_readyLock`), then
re-acquires `g_allProcLock`.

Policy initialization for a newborn, PID lookup publication, group lifetime
accounting and first enqueue share the birth critical section. Replacement
therefore cannot erase an initialized but not-yet-published task. Timeslice
reads and their expiry decisions also hold the ready lock. Idle identity is
PID zero, not a name prefix. A Ready task still on a CPU is republished by the
existing post-switch drain after its stack is released.

Registered policy modules must remain resident. Unload/unregister quiescence
is not implemented; these locking rules do not make scheduler-module unloading
safe. The timing/scheduling audit records the native test scope and limitations.

---

## Known Issues

### 1. Idle process naming for CPU > 9

`SchedulerInitApIdle` generates idle process names as `idle0` through `idle9`
using `name[4] = '0' + (cpuIndex % 10)`. For CPUs 10-63, the name wraps:
CPU 10 → `idle0` (same as CPU 0), CPU 11 → `idle1`, etc. This makes debugging
harder on > 10 CPU systems. Not a correctness bug.

### 2. SchedPolicyBoostAll doesn't update totalReady

When `SchedPolicyBoostAll` moves processes between queues (via `QueuePopFront`
+ `QueuePushBack`), the individual queue `count` fields change but
`state->totalReady` is correct because `QueuePopFront` decrements and
`QueuePushBack` increments `count` per-queue while `totalReady` isn't touched.
Actually, `PickNext` decrements `totalReady` when popping, but `BoostAll`
uses the raw `QueuePopFront` which decrements queue count but not `totalReady`.
Wait — `QueuePopFront` only modifies `q->count`, not `state->totalReady`.
And `BoostAll` calls `QueuePopFront` then `QueuePushBack`. Since `totalReady`
is only modified by `Enqueue` (+1), `Remove` (-1), and `PickNext` (-1),
`BoostAll` correctly doesn't touch it. The per-queue counts stay consistent.
**No bug here.**

### 3. Shared policy storage capacity

The policy state storage uses `SCHED_POLICY_STATE_CAPACITY` from `sched_ops.h`
(16 KiB). RR and MLFQ have compile-time size checks, and the hosted module
contract test checks the same bound. At 1,024 PIDs MLFQ requires 8,240 bytes;
the former 8,192-byte buffer allowed registration but refused selection.
Larger future policies still require an explicit capacity/allocation design;
this change does not establish safe hot switching under SMP load.

### 4. SchedulerKillThreadGroup state write race

`SchedulerKillThreadGroup` sets `p->state = Terminated` and `p->exitStatus`
without holding any lock, while the thread may be running on another CPU.
The scheduler timer tick will eventually see the terminated state, but there's
a window where the thread runs user code while marked terminated. The
`reapable` flag is only set if `runningOnCpu < 0`, which prevents premature
reaping, but the state transition itself is racy.

### 5. ReapTerminated drop-and-reacquire pattern

`ReapTerminated` drops `g_allProcLock` to call `ProcessDestroy()`, then
reacquires it and restarts the scan from index 0. This is correct but
potentially quadratic: each reap restarts the full scan. With a bounded system-wide task pool
this is bounded and fast enough for current workloads.

### 6. CPU affinity pinning prevents load balancing

`PinUserAddressSpaceToCpu` uses CAS to pin a process to the first CPU that
runs it. Once pinned, the process can never migrate. This is intentional
(no SMP TLB shootdown) but means workloads can become unbalanced if many
processes are pinned to the same CPU.

### 7. No SMP TLB shootdown

The fundamental constraint behind CPU pinning, eager fork copies, and several
other design decisions. Documented in plan.md and throughout the codebase.
Future work.

---

## Context Switch Flow

1. `DoSwitch(old, new, requeueOld)` validates both process pointers
2. CAS `newProc->runningOnCpu` from -1 to current CPU (double-schedule check)
3. Update per-CPU state: `currentProcess`, `cpuEnv`, TSS RSP0, syscall stack
4. Pin new process to CPU if not already pinned
5. Set `pendingRequeue` if old should be re-enqueued
6. Call `context_switch()` assembly (saves GPRs, FPU/SSE, CR3, FS base; publishes `runningOnCpu = -1` for old process)
7. **Return point**: `DrainPostSwitch()` — marks retired process reapable, re-enqueues old process

## Timer Tick Flow (SchedulerTimerTick)

1. Guard: return if scheduler not running
2. BSP only: `CheckBlockedWakeups()`, alarm timers, `ReapTerminated()`, policy `Tick()`
3. All CPUs: charge tick to current process
4. Idle CPU: try to pick a ready process
5. Non-preemptible (kernel mode): return early
6. Check timeslice: if not expired, return
7. Stopped process: remove from queue, switch to next or idle
8. Running process with expired timeslice: `TimesliceExpired()`, pick next, `DoSwitch()`

### `/proc/stat` scheduler counters

`ctxt` sums existing per-CPU committed task switches. The one-time switch
from each CPU's disposable bootstrap stack is excluded. Selecting the
current task again does not contribute. `procs_running` counts Ready and
Running tasks, including kernel workers and user threads, with PID-zero
idle tasks excluded. The membership and state census takes the ready lock
before the task registry lock. Reads add no separate switch-path counters.

`procs_blocked` counts only tasks that successfully enter a tagged
block-device completion wait. AHCI's interrupt-backed command wait is the
current source. Waking or timing out removes it from the count, and a
completion that races block admission never enters the count. VirtIO
block and USB mass-storage completion polling keep their caller runnable
and contribute no blocked task. Generic timer sleeps, pipe/socket waits,
futex waits and ownership/lock waits do not qualify. Additional storage
backends that genuinely suspend tasks for device completion should opt in
at that wait boundary.
