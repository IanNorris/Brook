# int29b launch stall

The archived kernel at SHA-256 `24b5b6867572c5491e0ba6629ca34c0d13cfc8a23d18b80893f0a48793bface9` was used for symbolization. Its build is `5710a0f9`.

| CPU | Task | Interrupted kernel RIP |
| --- | --- | --- |
| 0 | net_poll | `NetStartPollThread` worker |
| 2, 9 | compositor, stall_watch | `SerialUnlock+0x2a`, first instruction after `popfq` restored interrupt flags |
| 3 | Chromium NetworkService | `FileMappingGateSet::Lock`, walking a mapping record |
| 4 | Firefox | `Shootdown+0x6c2`, epilogue after releasing the TLB request lock and restoring interrupts |
| 5 | Chromium MemoryInfra | `VmmMeasureRange` |
| 7 | idle | `CpuIdleEnter` |
| 8 | Steam IPC | `VmmReadOwnedLeaf` |

The original watcher called KPrintf before collecting the per-CPU lines. The shared RIP identifies the serial ticket-lock release, including the watcher's own log activity. The TLB sample is also after release. The twelve fresh timestamps therefore describe recovery and cannot establish whether IRQs were enabled throughout the previous 7.6 seconds.

The serial lock previously covered polling the UART with instructions that kept interrupts disabled, both for the output thread and for direct diagnostics. This is a concrete latency and TLB-ack amplification path. After serial writer initialization, producers record output in the memory tail. The boot CPU timer drains at most one hardware FIFO per tick using a try-lock and a readiness test with no wait. The memory tail retains its usual overwrite policy when production exceeds UART throughput. UEFI, early kernel boot and the dedicated panic serial path still emit synchronously. This change bounds normal UART wait time. The cause of the original stall remains open.

The audit checked the inotify VFS mutex and EPOLLET generation updates. Neither appears in the original samples. Inotify uses the sleeping KMutex, which the new instrumentation covers, and the EPOLLET generation reads sampled in source are atomic. Earlier mapping and TLB samples still warrant attention if the stall returns.

## Lock evidence

Add `/etc/lock-watch` to the disposable initrd for a diagnostics run. The RTX builder accepts `--lock-watch` and includes the marker in the signed set. The watcher logs holds of at least 100 ms, including ones that ended before it was scheduled. It records the acquiring TID, CPU, address, lock type and up to six acquisition caller PCs. Kinds are plain spin (0), IRQ spin (1), scheduler mutex (2) and serial (3). Look for the two adjacent `lock-watch:` lines. An acquisition stack preserves the code that entered the lock even if the task moved or exited. IRQ or bootstrap stacks outside the known current task stack may have no caller frames. The bounded tracker reports dropped acquisitions when it fills. Keep the marker off during ordinary runs so the added metadata and stack walks do not perturb the workload.

Match a future log to its own ELF, and symbolize every nonzero PC with `addr2line -afCi -e BROOK.ELF <pc...>`. Keep the complete `stall-watch #` block plus the lock-watch records before and after it. The timer evidence is now copied before the checker starts printing.

## Offline launch burst

Run in the Brook development shell:

```sh
python3 scripts/test_launch_storm_qemu.py --build build/bl/release --output build/bl/candidate --lock-watch
python3 scripts/test_launch_storm_qemu.py --build build/bl/release --output build/bl/baseline --kernel /path/to/int29b/BROOK.ELF
```

Each test launches eight concurrent workers with 64 total execs and 2,048 rounds of tmpfs rename/unlink, file-backed mmap/fault/unmap, inotify and EPOLLET. The parent records its maximum monotonic scheduling gap. Pass requires every worker and edge/read check to finish. For a watchdog fixture, build a separate disposable kernel with `-DBROOK_REGISTER_TEST_HOOKS=ON` and add `--verify-watchdog` to the first command. This holds one mutex and one spinlock beyond the threshold and checks for stack records from both. Use the standard Release kernel for a desktop trial.


The four-vCPU TCG run passed on the original int29b kernel (2,312 ms total, 10 ms largest parent gap) and the patched kernel (2,720 ms total, 7 ms largest gap). The stall did not reproduce in this fixture. The watchdog test observed both controlled holds at or above 100 ms and recorded caller PCs resolving to `TestLockWatch`. The existing KMutex host suite also passed. These figures are functional controls rather than a performance comparison.
