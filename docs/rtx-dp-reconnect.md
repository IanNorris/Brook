# RTX DisplayPort reconnect

The int29b KVM capture shows both sinks on AUX 3 and 4 responding in D0 with zero lane status while the two scanout heads remained live. The old idle worker observed only AUX 3 and was suspended by the resident head-1 runner. Its manual retrain reached CR/EQ once on head 0, but that result did not survive the next sample. Software presentation counters only proved that the window channels were still accepting flips.

## Trial recipe

Use the accepted int29b desktop set's existing signed profile plan, firmware, ICD, keys and display flags on this branch. Add `--nv-dp-link-watch` to `scripts/build_rtx_smoke_files.py` with `--session desktop --nv-display`. The trial marker enables a one-second per-head watch. The same builder omits the experimental single-sink idle marker so it cannot obscure the capture. The watch only admits the pinned RTX VBIOS and validates the actual SOR attachment and DP protocol before accessing AUX. It reads DPCD and EDID and does not request a mode change or train a link.

1. Boot the trial set with both monitors awake. Run `bridge hardware nv-disp link-watch` and save both JSON rows. Expect `enabled=1` and `state=trained` on AUX 3 and AUX 4. `route-mismatch` means the live route differs and the watch skipped that connector.
2. Run `bridge hardware nv-disp driver desktop stats` to capture presentation counters. Switch the KVM away for at least five seconds, then switch back. Save link-watch output after roughly 1, 3 and 10 seconds and collect `nv-dp-watch:` boot log lines together with the existing display stats.
3. Leave the KVM selected. Power-cycle just one monitor, then the other. Capture both rows each time, with BG3 idle and again with Glass presenting. Record which monitors actually regain signal. For comparison use the normal fallback set with the same peripherals and renderer settings.

Look for `trained → disconnected → trained` or `trained → untrained → trained`, a loss count on the affected head, stable state afterward and no new failures on the other head. If the displays stay dark, retain the capture and use the established recovery boot. `unreadable` is AUX failure, distinct from a responding sink that reports no lock. EDID hashes cover the verified base block and all advertised extensions, up to eight blocks total. Each attempt has a 32 ms AUX budget, uses segment addressing after the first extension and retries failed blocks. The per-head `edid_result`, `edid_block` and `edid_errno` report the last read, even when a previous hash is cached. A changed hash detects a different advertisement and does not by itself identify a different active timing.

## RM reconnect trial

Add `--nv-dp-reconnect` instead of the observer-only flag to the same set recipe. It enables the link watch and requires GSP-RM autostart. The worker consumes RM hotplug and DP short-pulse notifications and checks both resident heads. Its one-second lane-status check still detects a KVM switch that keeps HPD asserted or fails to deliver an RM event.

It records the rate and lane count from the boot-trained link even if EDID fails. Compare `saved_rate` and `saved_lanes` before and after a power cycle. A known changed EDID blocks a fixed-mode retry. A responding sink with unreadable EDID can still recover using the saved settings. The worker checks DPCD capabilities, drains that head's pending copy or flip, writes D0 at 0x600 and allows 1 ms for power-up, then asks RM for the active display ID. It checks the RM SOR and DP protocol against the live pinned board route before issuing `DP_CTRL` for the existing SST link. It allows at most three attempts per loss and honours the requested delay. Two consecutive samples with aligned lanes at the expected rate reset CPU damage history and request a full compositor repaint. The scanout ring and output geometry stay in place.

On the RTX, capture the initial trained state of both heads before switching the KVM. Repeat the observer recipe, including direct monitor power cycling, and check `hpd_irq_wakes`, per-head `train_tries`, the RM retrain result in the log and two confirmation samples. Verify that both screens regain signal, their frames update under Glass, and an unaffected head keeps presenting during a single-monitor cycle. Keep the normal set as the fallback.

If automatic training fails, capture its RM stage before trying the manual
path. The manual recovery algorithm uses the same boot marker
(`/etc/nv-dp-reconnect`) as automatic training. On normal sets the
`nv-aux retrain` verb and the dp-idle wake worker use the legacy trainer. On the qualified board use `bridge hardware nv-aux retrain 3 1 2`
for head 0 or `bridge hardware nv-aux retrain 4 2 1` for head 1. Save
the `cr_tries`, `eq_tries` and `err` fields and check link-watch again
after 1, 3 and 10 seconds. The manual path uses the actual SOR clock and
lanes, powers up the sink, follows its VBIOS drive adjustments through CR
and EQ, and verifies lane lock after disabling the training pattern.
The int29hd manual attempt skipped D0, used the sink's maximum advertised
rate and replayed drive settings without following adjustment requests.
The trace has insufficient data to distinguish which step prevented CR.

The trial covers an existing fixed-mode SST output. A changed EDID, MST topology or reported PHY repeater requires separate mode and topology handling. The native display runner still provides the original mode. Host tests exercise the event decoding, route validation, command encoding and bounded retries. RM object admission, hardware training and visible recovery require the RTX trial.

- [Linux DRM DisplayPort helpers, including the D0 settle time](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/display/drm_dp_helper.c)
- [NVIDIA 570.144 DisplayPort controls](https://raw.githubusercontent.com/NVIDIA/open-gpu-kernel-modules/570.144/src/common/sdk/nvidia/inc/ctrl/ctrl0073/ctrl0073dp.h)
- [Nouveau RM display client, SOR routing, training and HPD/IRQ notification](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r535/disp.c)
