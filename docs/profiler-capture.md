# Sampling profiler capture

Use the debug command `prof start 2500 /tmp` for a 2.5-second capture in the
guest's initial mount namespace. A writable `/data/home` is another destination.
Omitting the directory still selects `/boot`. The destination directory must
exist. Capture files are created exclusively, so a name collision fails without
replacing an earlier capture. Wait until the next second before retrying.

`prof status` includes recording and final flush. A successful capture returns
to `Profiler: IDLE`. On error, status includes the errno, and the kernel log ring
records the path and the failing operation. The `PROFILER: writing to …` line
gives the guest pathname. Inspect the capture from the guest at that path. The
VM bridge's offline image export helper still expects a capture on the boot
image. Use `scripts/profiler_to_speedscope.py` with the exact capture kernel ELF
to symbolize the profile.

Recording includes up to 16 logical CPUs. `PROF_BEGIN` reports the number of
covered CPUs. The per-CPU limit and drop totals still apply.

## Sample one running thread

Send `prof sample TID` once. The reply contains the thread's incarnation and
errno 11 while waiting. Poll with `prof sample TID INC` to bind to the same
thread across PID reuse. A successful reply contains the boot tick, CPU, mode,
and the sampled instruction address followed by up to seven kernel return
addresses. User-mode samples contain the interrupted instruction address only.
A request that did not observe the thread during its 250-ms window returns
errno 110. Errno 16 means the diagnostic is serving another request. Samples
are taken at a LAPIC timer interrupt, so time with local interrupts masked
cannot be sampled until interrupts resume.

CPU sampling uses every local timer tick (1 ms at the standard 1 kHz LAPIC rate).
The optional fourth field in `PROF_BEGIN` is the sample period in milliseconds.
Converters continue to use 10 ms for older captures that omit it.

Use `prof frame PID 2500 /tmp` to start a short, group-targeted frame and wait
trace in a Release kernel. Up to 65,536 events per CPU are reserved only
during this mode. The trace uses the admitted native TSC or stable KVM clock.
Intel submission-detail and
scheduler ready markers still depend on their existing diagnostic hooks.

For user module attribution, preserve `/proc/PID/maps` during the capture and
pass `--maps TID=FILE` to the Speedscope converter. A comma-separated list of
thread IDs can share one snapshot. Labelled offsets are file offsets, and
only executable file-backed mappings are attributed. Use a snapshot from
the captured boot and process lifetime, especially when PIDs or mappings
change.
