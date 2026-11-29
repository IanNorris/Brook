# RTX DisplayPort reconnect diagnostics

The int29b KVM capture shows both sinks on AUX 3 and 4 responding in D0 with zero lane status while the two scanout heads remained live. The old idle worker observed only AUX 3 and was suspended by the resident head-1 runner. Its manual retrain reached CR/EQ once on head 0, but that result did not survive the next sample. Software presentation counters only proved that the window channels were still accepting flips.

## Trial recipe

Use the accepted int29b desktop set's existing signed profile plan, firmware, ICD, keys and display flags on this branch. Add `--nv-dp-link-watch` to `scripts/build_rtx_smoke_files.py` with `--session desktop --nv-display`. The trial marker enables a one-second per-head watch. The same builder omits the experimental single-sink idle marker so it cannot obscure the capture. The watch only admits the pinned RTX VBIOS and validates the actual SOR attachment and DP protocol before accessing AUX. It reads DPCD and EDID and does not request a mode change or train a link.

1. Boot the trial set with both monitors awake. Run `bridge hardware nv-disp link-watch` and save both JSON rows. Expect `enabled=1` and `state=trained` on AUX 3 and AUX 4. `route-mismatch` means the live route differs and the watch skipped that connector.
2. Run `bridge hardware nv-disp driver desktop stats` to capture presentation counters. Switch the KVM away for at least five seconds, then switch back. Save link-watch output after roughly 1, 3 and 10 seconds and collect `nv-dp-watch:` boot log lines together with the existing display stats.
3. Leave the KVM selected. Power-cycle just one monitor, then the other. Capture both rows each time, with BG3 idle and again with Glass presenting. Record which monitors actually regain signal. For comparison use the normal fallback set with the same peripherals and renderer settings.

Look for `trained → disconnected → trained` or `trained → untrained → trained`, a loss count on the affected head, stable state afterward and no new failures on the other head. If the displays stay dark, retain the capture and use the established recovery boot. `unreadable` is AUX failure, distinct from a responding sink that reports no lock. EDID hashes cover the verified base block and at most one verified extension. A changed hash detects a different advertisement and does not by itself identify a different active timing.

## Recovery integration still required

Brook currently owns scanout through the native GOP takeover and head-1 display runner. GSP-RM starts in keep-display mode. Brook has no `NV04_DISPLAY_COMMON` client that can verify its head-to-displayId mapping, and no RM display event subscription. The full link recovery must first qualify that ownership on the 570.144 firmware. Display IDs must be queried per head and checked against the active SOR and protocol. Guessing the display mask from an AUX channel could train the wrong connector.

Use the RM display-common object for HPD plug/unplug notifications and DP short-pulse events. Queue the identified connector to a display worker. Keep the link-status polling fallback even with events so a sink that never drops HPD is still covered. In the qualified RM path, query sink capabilities and the EDID, fence new flips on the target head, drain submitted flips, and use the full DP_CTRL setup and training path with checked return status and bounded firmware-directed retries. Verify aligned lane lock over later samples and resume with a full repaint. A changed or unsupported timing requires the display owner to atomically set the mode and rebuild the scanout geometry; the direct head-1 path currently copies its timing from head 0. Keep the existing renderer and buffer ownership until that mode transaction is implemented.

- [NVIDIA 570.144 DisplayPort controls](https://raw.githubusercontent.com/NVIDIA/open-gpu-kernel-modules/570.144/src/common/sdk/nvidia/inc/ctrl/ctrl0073/ctrl0073dp.h)
- [Nouveau RM display client, SOR routing, training and HPD/IRQ notification](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r535/disp.c)
