# Fatal-class signal diagnostics

In `hw_logs`, look for `FAULT_SIG` and the following
`FAULT_SIG_IMAGE` record with the same ID. The records are split to
fit the kernel log's 160-column limit. They report process and thread
IDs, Brook's task name, signal and siginfo code, original user RIP, fault
address where available, installed handler and alternate-stack selection.
The file-mapping offset is a byte offset in the mapped file. The main
image offset is relative to its mapped base. Module lookup uses the
retained, best-effort opening name of the mapping or the exec image name.
It reports unknown when the mapping lock is busy or the name is unavailable.

`via=fault` identifies normal synchronous exception delivery.
`via=legacy` identifies an older exception entry that terminates the
thread group without creating a signal-handler frame. `via=return`
identifies queued SIGABRT delivery. An immediately defaulted self-abort
uses the last syscall-entry RIP (`via=default`). Cross-task immediate
aborts use the latest stable register sample (`via=sample`). That sample
may be stale or missing. The handler/alternate-stack flags describe the
disposition and stack selection at delivery, even if the handler does
not return or the kernel subsequently refuses an invalid user frame.

A kernel worker emits the records through KPrintf. Fault entry takes only
bounded snapshots and a non-waiting mapping lookup. Four reports per
process generation are admitted per one-second window. Full-queue losses
are reported separately. The existing core policy still controls core
creation. Records contain no stack bytes or saved general-purpose registers.

The offline guest fixture exercises handled SIGSEGV, file-backed SIGBUS,
mapped-code SIGILL and SIGABRT, immediate default SIGABRT, and terminating
TRAP and FPE. It also checks per-process rate limiting, attribution to the
mapped file at offset 4096, and that a user-generated SIGSEGV does not appear
as a hardware fault. One guest CPU isolates the serial oracle from the older
raw exception UART writer, whose output can interleave on SMP.

```sh
nix-shell --run 'python3 scripts/test_fault_signal_qemu.py --output build/fault-qa'
```
