# Per-thread diagnostics

These tools show what a busy or hung thread is doing. The shared logic is in
`src/kernel/src/thread_diag.h`, tested by `test_thread_diag` (host) and
`scripts/test_thread_diag_qemu.py` (QEMU guest).

## Thread names

`prctl(PR_SET_NAME)` and writes to `/proc/<pid>/task/<tid>/comm` set a 16-byte
comm for each thread, as on Linux. `pthread_setname_np` uses both. The
following files show it:

- `/proc/<pid>/task/<tid>/comm`
- field 2 of `.../stat`
- the `Name:` line of `.../status`

`/proc/<pid>/comm` is the leader's comm. A write is accepted only from the
target's own thread group, and other callers get EINVAL. The name is cut to 15
characters and one trailing newline is dropped. Threads inherit the comm on
fork and clone, and exec clears it.

If the comm is unset, the files show the kernel name (`proc->name`). The comm
file cuts that name to 15 characters. Kernel code that matches processes by
name (`strace <name>`, bridge app lists) still uses `proc->name`.

## Current syscall

Syscall entry records the syscall number and an entry tick, and the return
clears the tick. While the thread is inside a syscall, running or blocked,
`/proc/<pid>/task/<tid>/syscall` and `/proc/<pid>/syscall` print
`nr a0 a1 a2 a3 a4 a5 sp pc`. Outside a syscall they print `running`, because
Brook doesn't track the live user registers there.

## Syscall histogram

`/proc/<pid>/task/<tid>/brook_syscalls` counts this thread's syscalls by
number, including Brook's 0xB00 block. It prints a summary line and then one
`nr count name` line per syscall, highest count first:

    # total 646998 window_ms 812 current 24 for_ms 0
    24 646990 sched_yield
    1 8 write

`window_ms` is the time since the last reset. `current` is the syscall the
thread is in now, or -1, and `for_ms` is how long it has been there. Any write
resets the counts, for example `echo 0 > .../brook_syscalls`. Only the owner
or root can reset them.

## Strace to the kernel log

By default, strace output goes only to the serial port. The `klog` option
sends one KPrintf line per syscall to the log ring instead, which `/dev/klog`
and the bridge's `hw_logs`/`vm_logs` can read. It is limited to 200 lines/s
per thread group. When the next one-second window opens, one line reports the
number of suppressed lines:

    [strace:29] sched_yield(0x0, 0x0, 0x0, 0x0, 0x0, 0x0) = 0 comm=diag-spin
    [strace:29] ... suppressed 1933176 lines for tgid 20 (limit 200/s)

Path arguments of the open, stat and exec families are copied into the
record.

You can turn it on in three ways:

- **Bridge debug command** (`hw_command`/`vm_command`): `strace <tid> klog`.
  Category filters can go before `klog`, for example `strace 1234 io klog`.
  `strace off <tid>` turns it off.
- **kconsole:** `strace <pid|name|all> klog`, and `strace <pid> off`.
- **At launch:** `run --strace-klog <path> [args]`.

The target is one task, so pass the busy thread's tid. Tasks created after
tracing is enabled inherit the setting. Each KPrintf line is also written to
the serial port and to the kernel TTY when it is active.
