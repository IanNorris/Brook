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
system CPU. The remaining system metrics come from the same one-second
samples and the final sample:

- `context_switches_per_second` uses the change in measured `ctxt` and elapsed
  monotonic time. A missing, zero, malformed or reset kernel counter makes the
  rate unavailable. A valid interval with zero new switches gives 0.
- `runnable` is the instantaneous `procs_running` value, which counts ready
  and running tasks together. `run_queue_depth` remains `null`.
- `tagged_io_blocked` is Brook's `procs_blocked` count of completions waiting
  in tagged AHCI sleeps. Other I/O, futex and pipe waits are outside this
  count. On Linux this field is `null` because Linux reports a different
  quantity under the same proc key.
- `rain_intensity` is the compositor's applied intensity between 0 and 1.
  It uses only `rain.intensity` in a complete snapshot from
  `/tmp/brook-desktop-stats.json`, no more than three seconds old, with a
  live renderer PID. A dry present gives 0. Old renderers, stale snapshots
  and an unavailable presented intensity give `null`.

The old Brook placeholder counters make all three scheduler metrics `null`.
The renderer's requested intensity and debug override are outside the sample.

`stress.h` is the shared runner interface. A future GTK UI can launch the same
foreground runner as a subprocess, consume the JSON sample stream and send
SIGTERM when Stop is pressed or the window closes. This lets the worker
supervisor fork and reap independently of the UI process.

`test_glass_stress_config` checks presets, bounds and metric source fixtures. The Linux host regression
`test_glass_stress_headless`, labeled `stress`, restricts itself to at most two
CPUs and checks the three presets, actual wakes and memory touches, stop timing
and worker failure reaping. Keep the normal Brook host build lock on the stress
run. For guest acceptance, run Calm, Busy and Storm in QEMU and verify that
each JSON report contains real latency and that an interrupted run reaps every
worker in under 200 ms. The UI, its launcher entry and the compositor rain
request are separate work.

## Live control for the GUI

`brook-glass-stress --headless --stream --control` uses a private stdin pipe.
Send `SET <id> <cpu-percent> <wakeups-per-worker-second> <interactive-percent>`
followed by a newline. IDs are strictly increasing nonzero unsigned 32-bit
integers. CPU and mix take 0–100; wakeups take 0–10000. A control line holds
at most 95 bytes before its newline. Invalid lines emit a control error and
leave the previous settings active.

An applied reply carries the ID and the three accepted values. It is emitted
after every worker observes the update at a duty-window boundary. Live mix
changes the worker's burst/yield behavior; nice values remain spread across
the pool. The GUI handles thread changes by reaping the old pool before
starting the new one. Memory stays fixed within a run.

EOF requests worker teardown, including during a pending configuration.
A controlled runner also stops if stdout cannot be drained. With a separate
`--json` file, the terminal sample records `output-backpressure` after all
workers have been reaped. Headless runs without `--control` do not poll stdin.
# Grouped workers and priority statistics

`--threads` is the total workload thread count, up to 64 times the available
CPUs. `--processes` distributes them over up to 256 child process groups, with
no empty groups when fewer threads are requested. Each group stops trying
further thread starts after a failed creation. The others remain independent.
`spawn_failures` counts actual failed calls by errno, and `workers_unstarted`
includes requests skipped when a group reaches a limit. `spawn_cap_reached`
distinguishes a resource cap from other errors.

Storm requests four times the available CPUs and up to eight groups. Beyond
limits requests the maximum settings, which may still fit on a particular
machine. `--describe` reports an available task-slot snapshot where the Brook
allocator or a Linux cgroup provides one, and any observable finite Linux
task limit. A group's leader consumes a slot independently of its workers.
Unavailable limits are null. Actual spawn failures are decisive because the
slot estimate can change with other activity between Describe and Start.

`--priority equal|mostly-normal|wide-spread` selects the requested priority
distribution. Reported bands correspond to requested nice values, and the
expected nice-weight share uses each admitted worker's effective nice after
any fallback. `idle` is an opportunistic band only when `SCHED_IDLE` succeeds.
Its expected weighted share is unavailable and it does not enter the Jain
index. Permission failures fall back to nice 0 where allowed and remain visible
in the requested bands. Mix changes work bursts and yields independently.

The Jain index compares cumulative CPU service per worker divided by effective
nice weight. It describes distribution in the workload, with a weight-based
reference most relevant while contending. Workers deliberately sleeping or
reaching a duty limit can also change it. Wake latency histograms are cumulative
per run. Each final row has sparse `[inclusive_bound_us, count]` pairs, with
`null` as the last bound when the overflow bucket has samples. The checkpoint
and service-event fields are estimates based on workload observations. On
Brook with an admitted synchronized clock, exact probe measurements replace
them for a band after every worker has supplied a snapshot. They count actual
dispatches and completed uninterrupted ready intervals since each worker
armed. Runs/s sums each worker's lifetime rate over that worker's own last
snapshot interval. Other kernels leave the exact fields null.
