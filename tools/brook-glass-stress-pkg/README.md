# Glass Stress headless runner

```sh
brook-glass-stress --headless --preset storm --duration 60 --json out.json
```

Calm targets 20% CPU with one worker per available CPU. Busy desktop targets
55% with two workers per CPU and 2,000 requested wakes per worker per second.
Storm targets 100% with four workers per CPU and 10,000 requested wakes per
worker per second. CPU and worker defaults use the online CPUs reported by
`/proc/stat` that are also in the process's affinity mask when it is available.
`--cpu`, `--threads`, `--wakeups`, `--mix` and `--memory-mib` can override the
preset. `--mix` is the percentage of short-burst workers. Memory is a single
group budget split over the workers, with a maximum of 1 GiB and half the
reported MemAvailable. It defaults to zero.

The runner stays in the foreground. It ramps over one second, never schedules
work beyond 1,800 seconds and handles SIGINT and SIGTERM by stopping and
reaping the workers. It reports the stop time, each run's worker count and the
first unexpected exit or signal. An unexpected worker exit makes the command
fail and stops the rest of the run. The workers also check for supervisor
loss. The live `--stream` option emits one newline-delimited JSON sample per
second and a final sample on stdout. The caller must keep reading that pipe.
The final sample can also be written to a separate `--json` path.

A worker first satisfies its CPU budget in each staggered duty window. It then
requests timed wakes during the remaining time. Interactive workers yield
between short CPU bursts. A worker records wake latency only after a real
absolute monotonic sleep returns. The reported wake count depends on the time
available after the CPU budget and the scheduler timer resolution. Latency
percentiles are histogram upper bounds and the max is the
maximum observed latency. CPU percentages are derived from /proc/stat, span
the whole interval in the final report and include other runnable work on the
machine. CPU duty settings are workload targets, so they need not match total
system CPU. The runner uses the context switch counter only when /proc/stat
exposes a working value. Brook currently returns a placeholder for it, so that
field is `null` on Brook. Run-queue depth and applied Glass rain intensity are
also `null` pending measured kernel and renderer sources.

`stress.h` is the shared runner interface. A future GTK UI can launch the same
foreground runner as a subprocess, consume the JSON sample stream and send
SIGTERM when Stop is pressed or the window closes. This lets the worker
supervisor fork and reap independently of the UI process.

`test_glass_stress_config` checks presets and bounds. The Linux host regression
`test_glass_stress_headless`, labeled `stress`, restricts itself to at most two
CPUs and checks the three presets, actual wakes and memory touches, stop timing
and worker failure reaping. Keep the normal Brook host build lock on the stress
run. For guest acceptance, run Calm, Busy and Storm in QEMU and verify that
each JSON report contains real latency and that an interrupted run reaps every
worker in under 200 ms. The UI, its launcher entry and the compositor rain
request are separate work.
