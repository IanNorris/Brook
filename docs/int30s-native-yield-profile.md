# int30s native syscall and submit profile

The native C dispatch now obtains the issuing thread from the GS slot
published by the entry code and uses the same pointer through dispatch and
diagnostic exit. The untraced yield uses that pointer for the scheduler's
empty-queue policy test. The syscall still runs through seccomp, timing,
paging admission and trace selection before reaching the fast case.
Register publication, FP state, the return signal check and the IA-32
entry are unchanged.

## Matched KVM measurement

Three sequential q35 boots used four vCPUs, EEVDF, the same guest workload,
and the same yield-fast and wake-idle settings. The candidate was between
two boots of the same `d8e64ad0` baseline build.

| Guest metric, µs | Baseline | Candidate | Baseline repeat |
| --- | ---: | ---: | ---: |
| Solo yield mean, idle-CPU workload | 0.33 | 0.29 | 0.35 |
| Solo yield mean, saturated workload | 0.35 | 0.30 | 0.35 |
| Yield-to-run median, idle-CPU workload | 0.5 | 0.4 | 0.5 |
| Yield-to-run median, saturated workload | 0.5 | 0.4 | 0.5 |
| Wake-to-run p99, idle-CPU workload | 52.1 | 52.4 | 51.2 |
| Wake-to-run p99, saturated workload | 242.5 | 242.2 | 244.3 |

All three existing workload gates passed. These are synthetic latencies
and describe these boots only. The BG3 poll loop still consumes whatever
CPU time the scheduler gives it. Check its CPU time, yield throughput, GR
busy and frame distribution on a matched attended RTX run.

The overnight scheduler setting was EEVDF with yield-fast on and wake-idle
off. A separate matched baseline/candidate pair under those flags measured
mean solo yield at 0.39/0.28 µs for the idle-CPU workload and 0.36/0.30 µs
for the saturated workload. Both guests completed the workload and rejected
native `sched_yield` with the configured seccomp errno after each timed run.

The plain and NVIDIA Bridge v3 Release builds linked, all 495 non-stress
host tests passed, and the guest fault-signal fixture passed all nine
cases and its attribution checks.

## Render submit attribution

The exact overnight RTX ELF matches the staged int30s kernel SHA-256
`e28b007f40ac0807a63864d6f2329729c4c988769b81b74fea50bf448a7a7d35`.
Thread 977 had 5,710 samples. Of its 1,758 `NvdChannelSubmit` leaf samples,
1,749 land at `0xffffffff804b6382` (`+0xc2`), and another three at its
adjacent ticket comparison. The disassembly shows the return from
`NvAuxSharedLock`, ticket acquisition, then `pause` and polling its
serving counter. The hottest RIP is before PRAMIN setup, the FIFO
flush, USERD publication and the GPU doorbell.

This identifies contention on the shared NVIDIA AUX/display lock as the
submit-thread cost in this capture. The profile does not identify the lock
holder. One candidate is the Glass display path, which calls the CE wait
hook with the lock held. The fullscreen-copy path shares that wait.
Compare the per-head `stats_ce.ce_wait_us` delta across the arms alongside
the render thread’s lock-loop samples. The lock also protects PRAMIN window changes, so splitting it
without tracking the owner and critical section would risk inconsistent
mappings. Compare the same thread's lock-loop sample share in the fullscreen
A/B, in a separate short profiling interval. If contention remains, measure
the lock's acquire delay and hold time by call site for display/CE and
render operations before changing their lock scope.
