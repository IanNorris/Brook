# RTX Glass scanout band trial

This patch is based on int29 `5710a0f9`. The int29b capture reports visible horizontal corruption during sustained vkcube even though every slot write in that window was a full-frame Glass CE copy. A separate recovery window shows mixed Glass and partial software slot writes. The two windows require separate checks.

## Slot ownership

The flipper treats the scanning slot, the pending UPDATE, and the previous front as read-only. It retains the previous front until a subsequent LOADV observation. The mailbox can replace only a software-queued frame, which has never been sent to the hardware. A write also checks the hardware ARM offset and ISO handle. Both CE producers check before the kick. Software CE checks again before repairing pixels or arming a completed slot. `stats_glass_retry.ce_write_owned` counts attempts the guard blocked; no copy is submitted for these attempts.

A successful Glass copy invalidates the software repair age for all slots, including slot A. A slot tagged with a Glass epoch gets a full software repair on reuse before the epoch can be cleared. An uncertain software CE completion now quarantines the destination and retains any source mappings until reboot. Software switches away from the old shadow and repairs another slot.

## Operator check

1. Build the same signed RTX set as the int29b trial with this branch and the same Glass, firmware, ICD and profile flags. Use the normal trial/rollback flow. No special test marker is needed.
2. Start one continuous native vkcube with Firefox closed. Leave the mouse still for at least two minutes. Repeat three times. Take before/after `bridge hardware nv-disp driver desktop stats` and preserve the log and both-head observations. View the physical displays or use an external recording because a screenshot may capture the composed frame before the scanout defect.
3. Exercise software takeover separately, for example pause the resolved VKRENDER PID briefly with SIGSTOP, let the present lease expire, then SIGCONT the same process. Compare the first software slot writes and the subsequent Glass recovery on both heads. The first software write into a Glass-owned slot should repair the full output (or copy its complement plus the full direct layer when active). Subsequent unchanged software frames may return to age-limited repair.
4. Record `replaced`, `slot_busy`, `ce_write_owned`, `software_ce_quarantined`, `completes`, `loadv` and Glass/software write counts on both heads. Expect no bands, no persistent head loss, and no confirmed CE write into a scanning slot. The extra ownership delay can increase backpressure in a two-slot ring. Compare presents/s against the baseline. A nonzero blocked-attempt count needs the matching kernel log and ARM snapshot before changing the guard.

The host model drives 25 replacements per head without a LOADV and asserts byte stability for the protected slots. It then advances LOADV one boundary at a time and tests a Glass-to-software transition with partial damage on all three slots. The model cannot establish physical absence of bands.
