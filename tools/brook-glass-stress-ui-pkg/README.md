# Stress

Open **Stress** in the System category. Space starts or stops the selected
workload. CPU load, Wakeups and Mix apply during the run. Threads changes
reap and replace the worker pool without resetting the 30-minute limit.
Memory is fixed for the run. The runner ramps up over one second and checks
the memory budget against current MemAvailable. Closing the window requests
Stop and waits for the runner to reap the worker processes.

The UI launches the packaged headless runner directly and reads its JSON
samples. `brook-glass-stress --describe` supplies the presets and machine
limits. The CPU, two wake charts and applied rain chart retain one minute
of samples. CPU is system utilisation, and the core bars are in CPU ID order.
Wake percentiles in each sample describe the current worker pool. Runnable is the
exported process count. The scheduler ready-queue depth has its own field.
Rain is the intensity most recently reported by Glass. Missing measurements
display as an em dash.

The app requests Glass and rain on GTK's own Wayland surface. It makes the
body transparent after the compositor admits it. The fallback uses the
matching Opaque chrome palette. The desktop's rain policy still decides
whether the opted-in surface shows rain.

## Attended RTX check

1. Launch Stress from System. GTK requests 720 × 520 logical pixels. Brook's
   current Wayland compositor gives ordinary windows an initial 800 × 600
   configure. Resize to 560 × 420 and check that the controls and footer
   remain reachable by scrolling. Check the desktop's Light and Dark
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
4. Copy results and paste into a desktop text editor. Check that the pasted
   settings and wake statistics match the run.
