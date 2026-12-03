# Stress

Open **Stress** in the System category. Space starts or stops the selected
workload. CPU load, Wakeups and Mix apply during the run. Total threads uses
a logarithmic slider up to 64× the available CPUs. Processes spreads those
threads across up to 256 subprocesses. Each group requires one thread, so
the controls and readout show the effective group cap when the request is
higher. Select Equal, Mostly normal or Wide
spread to choose how work is distributed across priorities. Threads,
Processes and Priority changes replace the reaped worker pool while keeping
the run's original 30-minute cap. Memory stays fixed for that run. When the
engine reports available task slots or a system ceiling, an amber mark
shows the estimated thread boundary for the selected number of groups.
The hint turns amber when the selection exceeds that boundary. Beyond
limits selects the maximum request and can still fit on an unconstrained host.

The live readout charts system CPU, wake latency, applied rain and the
weight-normalised fairness index over up to a minute. CPU bars are ordered
by CPU ID. The band table shows measured and expected CPU share, wake
latency p50/p99/max, runnable delay and run rate. When the kernel measures
are unavailable, Probe gap shows the longest delay between runnable
checkpoints, and Steps/s counts workload service events. An em dash means
unavailable. Idle appears only when the engine admits SCHED_IDLE workers
and has no conventional nice-weight expectation. A negative-nice denial
is shown on its requested band, with the worker running at nice 0.
Process and thread counts, limit hits and errno details appear with the
readout and in Copy results. Max values describe workers in the current pool.

The app requests Glass and rain on GTK's own Wayland surface. It makes the
body transparent after the compositor admits it. The fallback uses the
matching Opaque chrome palette. The desktop's rain policy still decides
whether the opted-in surface shows rain.

## Attended RTX check

1. Launch Stress from System. GTK requests 720 × 520 logical pixels. Brook's
   current Wayland compositor gives ordinary windows an initial 800 × 600
   configure. Resize to 560 × 420 and check the compact controls and footer. Check the desktop's Light and Dark
   palettes at 4K.
2. In **Settings → Appearance → Rain on glass**, select **On** and
   **CPU only** at 100%. Capture the Stress window and taskbar during
   sustained Calm and Storm runs in both palettes. Compare the readout with
   the renderer's applied rain intensity. Confirm that **App decides**
   shows rain in the Stress body while the taskbar stays dry, and that
   **Off**, the boot disable and a fullscreen game pause the effect.
3. Save the p99 wake lateness and the CPU/GPU compositor cost in each run
   and compare Storm cost with d3int6 at the same scale and output mode.
   Check that Stop and window close report full worker reap within 200 ms.
4. Select Storm and Wide spread. Verify negative nice denials and an Idle
   row if admitted. Change Processes while running and verify full reap
   before the replacement starts. Copy results into a text editor and
   compare the band stats against the readout.
