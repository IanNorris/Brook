# Scoped wait completion statistics

The default is off. Wait entry then performs a single relaxed enable read
with no clock access, identity lookup, user-data reads or counter locking.
The armed collector aggregates exactly one result from each returning
syscall in its scope, into 200 fixed, unsigned 64-bit counters. It stores
no pointers, payloads, environment or per-event logs.

## Capture controls

Use the managed RWX bridge for the changing commands below. Read through
`hw_stats` or `vm_stats` with `wait_details: true` for a typed snapshot.
The underlying `wait-stats status` verb is the only wait-stats command
admitted on the authenticated P2 read-only guest route.

| Command | Behavior |
|---|---|
| `wait-stats on` or `wait-stats on all` | Start a new, empty capture across user tasks. |
| `wait-stats on pid N` | Start empty and select a live global thread group ID and its leader incarnation. |
| `wait-stats on tid N` | Start empty and select one live global thread ID and its incarnation. |
| `wait-stats off` | Freeze the existing capture. |
| `wait-stats reset` | Clear counts and the overflow indication without changing the selected scope or enable state. |
| `wait-stats status` | Return a coherent copy. |

Every change advances the generation. A wait started before enable, or
one completing after a generation change or disable, is excluded. Scope
uses incarnation as well as number, so a recycled ID cannot join a trace.
On counter overflow, that counter stays at its maximum and the snapshot
reports `saturated` until reset or a new capture. If the generation itself
is exhausted, capture stays disabled with an explicit error. Existing
kernels lacking the API advertise the requested typed details as unsupported.

## Read the matrix

The top-level `buckets` and `outcomes` arrays define the corresponding
axes of `counts[family][bucket][outcome]`. A requested duration is the
unrounded ABI-relative input, or the remaining absolute deadline when
its requested clock is first sampled. Already expired deadlines use
the zero bucket. `unknown` means the handler never reached a validated
timeout value. An indefinite request is a bucket even when it later returns
ready, interrupted, or an error. The table shows completions during the
window. It does not report calls still blocked after capture ends.

Families are sleep (both sleep calls), futex (ordinary and bitset waits,
waitv, blocking PI lock variants, and rejected wait-requeue PI),
poll/select (poll, ppoll, select and pselect6), and epoll (wait and pwait).
Legacy wake/requeue, trylock, and unlock operations do not count. Existing
epoll_pwait2 is absent on this base. When it lands, place one Epoll scope at
its public entry point and record the original validated timespec before any
deadline conversion.

| Outcome | Meaning |
|---|---|
| expired | Sleep succeeded at its deadline, the FD wait returned zero, or futex returned ETIMEDOUT. |
| woken | An FD wait returned ready or futex reported success through its queued wait path. |
| interrupted | EINTR or a Linux internal signal-restart return at that syscall attempt. |
| immediate | A futex value mismatch (EAGAIN) or successful PI acquisition without joining its PI queue. |
| error | Other negative returns. |

A positive ready result can occur before the task has slept. Treat the
matrix as API attempts and completions. It is not a count of scheduler
deschedules or wall-clock waiting time.

## Withers reproduction

1. After the waiter counters ship, record the exact set, boot identity,
   EEVDF/RR selection and timer setting using the managed relay. Capture
   an idle snapshot and confirm the collector starts disabled.
2. Choose the current BG3 global process ID from the boot's process list.
   For a first pass prefer `wait-stats on pid N` to include Wine threads
   in that thread group. For a repeat choose `tid N` on a specific
   render/submit or ServerWorker thread. Record the returned incarnation.
3. Capture a quiet 30-second settled Withers scene with attribution and
   unrelated profiler collection off. Turn the scoped collector off and
   fetch a typed snapshot. Record all counts, scope, generation and
   saturation along with the scene and exact wall-clock interval.
4. Repeat the same scoped window on the matched timer variant and record
   frame time independently. Compare completed sub-millisecond vs
   1–2 ms timeout buckets, readiness and interrupted or immediate
   outcomes. A large indefinite row alone cannot establish timer latency.
5. Use the existing timer-baseline fixture for a direct syscall duration
   comparison on either kernel. The scoped guest probe in this directory
   checks the wait counters themselves, including interruption, invalid
   input, an indefinite shared futex, and nested wrapper counting.

Keep the collector disabled outside the capture window.
