# RTX monitor standby, wake relink and injected link loss: unattended test

Branch `claude/rtx-standby-11dec` (child of the confirmed Trial 2c line). The Trial 2c preset is unchanged.

## What changed

- **Standby is DPCD sink power, not unplug.**
  - Idle timeout, or `display standby`: Glass presents to the head are held, so the last frame stays in VRAM and the head is excluded from Glass like a dp-idle head. Then the driver writes DPCD `0x600 = 2` (D3) and reads it back.
  - The head, the SOR, the link configuration and the RM route are left alone.
- **Wake** (any input, `display wake`, or turning the policy off):
  1. Write `0x600 = 1` (D0) and re-read until the sink reports D0 (10 reads, 1 ms apart).
  2. After 50 ms, read DPCD `0x202`–`0x205`.
  3. If CR, EQ and symbol lock hold on every lane and lanes are aligned, resume presents with a full repaint.
  4. Otherwise retrain: native in-place training first, then GSP-RM DP_CTRL plus stream restore.
  5. Up to 3 tries, 0 / 0.5 s / 2 s apart.
  6. After a resume, confirm the link at +1, +3 and +6 s. A drop pauses the head and retrains within the same 3-try budget.
  7. When the tries are used up, the head is handed to nv-dp-watch managed recovery. Any later input retries the wake (at most every 5 s).
- **Head 0 relink fix.** Every relink now tries native in-place training first, with VBIOS drive-table levels, through `DpTrainer<Recovery>` (the trainer head 1's bring-up uses). This covers both standby wake and nv-dp-watch recovery after a link loss. GSP-RM's DP_CTRL stays as the second tier, because it refused head 0 every time with `dp_error=80000000`.
- **Feature flags** (Settings, live, no restart):
  - `nv-display-standby` is on by default on this image. The `/etc/nv-display-standby-off` marker turns it off.
  - `display-standby-minutes` takes 1, 5, 10, 15 or 30. The default is 10.
  - Idle inhibitors (a fullscreen game or video through Wayland idle-inhibit) hold the timer.
- **Injected KVM link loss.** These commands drive the real nv-dp-watch paths:
  - `display unlink <h>` switches the source main link from video to TPS1, which stops the stream; the sink loses EQ and symbol lock.
  - `display hpd <h> low|high` forces this head's HPD reading low, adds a synthetic HPD event, and drops the link. `high` clears the forced level and posts a synthetic matching plug, which refills an exhausted retry budget the way a real plug does.
  - Recovery after either command is the ordinary watcher path: pause, then `TryDpRecoveryLocked` → `RelinkDisplayLocked` (native, then RM), then readmission once the lanes have been stable for 2 s.

## Commands

All commands go over the debug bridge as `bridge hardware display ...`. Each reply is JSON.

| Command | Effect |
|---|---|
| `bridge hardware display standby status` | One policy line, then one `nv_standby_head` line per head. |
| `bridge hardware display standby now 0` | Put head 0 in standby now. Also takes `1` or `all`; with no argument it means `all`. |
| `bridge hardware display wake 0` | Wake head 0. Also takes `1` or `all`. |
| `bridge hardware display standby on` / `off` | Live policy switch through the same setter the feature flag uses. Not persisted. |
| `bridge hardware display standby minutes 1` | Live timeout through the feature flag's setter. Accepts 1, 5, 10, 15 or 30. Not persisted. |
| `bridge hardware display standby seconds 20` | Test override, 10 to 86400 seconds. Lasts until the next change of minutes. |
| `bridge hardware display unlink 0` | Injected source-side link loss on head 0. |
| `bridge hardware display hpd 0 low` | Injected HPD deassert on head 0, which also drops the link. |
| `bridge hardware display hpd 0 high` | Injected HPD assert plus a synthetic plug. |
| `bridge hardware nv-disp link-watch` | The existing watcher status: state, `present_paused`, `train_tries`, `retry_exhausted`. |

The status per head has these fields:

- the standby state: `state`, `power_write`, `power_errno`, `power_read`;
- the link: `dpcd_202` (bytes `0x202`–`0x205` in hex);
- retraining: `retrains`, `retrain_ok`, `retrain_tier`, `retrain_errno`, `tries`;
- counters: `standbys`, `wakes`, `wake_fails`, `fallbacks`, `restored`;
- timing: `since_flip_ms`, `in_state_ms`;
- the watcher: `watch_state`, `watch_paused`, `watch_tries`, `watch_readmits`;
- injections: `injected_unlinks`, `injected_hpd`;
- `reason`.

The states are `active`, `standby`, `waking`, `checking`, `retrain`, `confirming` and `failed`. Requests are queued and run on the next nv-dp-watch tick (100 ms), so poll the status.

## Expected klog lines

Every standby line starts with `nv-standby:`. Native training lines start with `nv-dp-native:` and watcher lines with `nv-dp-watch:`.

Boot:
```
nv-standby: boot policy on after 10 min (image default)
nv-standby: policy timeout_s=600 enabled=0
nv-standby: policy on timeout_s=600
```

Standby, success:
```
nv-standby: idle timeout 600s heads=3            (idle path only)
nv-standby: bridge request standby heads=1       (command path only)
nv-standby: head=0 standby: DPCD 600<-2 rc=0 readback=2; presents held
```

Wake, success:
```
nv-standby: input wake heads=3                   (or: bridge request wake heads=1)
nv-standby: head=0 wake start (standby 60123ms)
nv-standby: head=0 D0 rc=0 readback=1
nv-standby: head=0 link after D0 good|LOST rc=0 dpcd=77770181
nv-dp-native: head=0 sor=1 link=2 bw=14 lanes=4 ef=1 cr=1 eq=1 ... rc=0 stage=native: trained   (only if LOST)
nv-standby: head=0 retrain try=1 tier=native rc=0 result=ok dpcd=77770181                       (only if LOST)
nv-standby: head=0 stream restored (link kept|retrained); presents resumed, full repaint; confirming
nv-standby: head=0 wake OK: link stable 6000ms after resume (retrains=N)
```
Count **`wake OK`** per head.

Failure and fallback:
```
nv-standby: head=0 D3 FAILED rc=-6; staying on
nv-standby: head=0 retrain try=1 tier=native+rm rc=-5 result=FAILED dpcd=00000000
nv-standby: head=0 link dropped during confirm stage=1 ...
nv-standby: head=0 wake FAILED (<reason>); fallback: managed recovery / re-modeset
nv-standby: head=0 handed to nv-dp-watch managed recovery (presents held, relink queued)
nv-standby: WARNING head=0 dark; dark_heads=1 [(ALL HEADS DARK; input retries every 5 s)]
nv-standby: head=0 recovered by managed recovery; active
nv-standby: head=0 wake retry after failure
```
The fallback is not a true re-modeset. A live head cannot be safely re-modeset: head 0's preflight requires the exact GOP state, and head 1's requires the GOP core state. The fallback is nv-dp-watch's managed relink, with its own budget, and readmission.

Injected link loss and recovery:
```
nv-dp-watch: head=0 INJECTED unlink: SOR1 link 2 main link forced to TPS1 (pattern 10101010 -> 01010101); recovery left to nv-dp-watch
nv-dp-watch: head=0 INJECTED HPD deassert (synthetic; the sink stays powered)
nv-dp-watch: INJECTED HPD event plug=1 forced_low=0
nv-dp-watch: head=0 aux=3 trained -> untrained|disconnected ...
nv-dp-watch: head=0 relink tier=native ok lane=777701
nv-dp-watch: head=0 relink tier=native rc=-5 stage=...; trying RM      (native failed)
nv-dp-watch: head=0 readmit=relink hpd=1 train=0 stage=native retrain, confirming try=1
nv-dp-watch: head=0 readmit=stable hpd=1 train=0 refreshing scanout (readmits=N)
```
Count **`readmit=stable`** per head, or `watch_readmits` in the status. A failure shows `readmit=relink ... train=-5` with rising `try=`, then `retry_exhausted=true` in `nv-disp link-watch`.

## Cycle plan

Run these steps in order. Before the next case, check that both heads are `active` and that `watch_state` is `trained` on both.

1. **Baseline.** Run `display standby status` and `nv-disp link-watch`, and take a frame capture.
2. **Head 0: 20 cycles.** Run `display standby now 0`, wait 10 s, run `display wake 0`, then poll until the state is `active`, which takes at most about 8 s. Expect 20 `wake OK` lines for head 0, with `wake_fails` and `fallbacks` at 0. Head 1 must keep presenting throughout: its `since_flip_ms` stays small while the desktop is changing.
3. **Head 1: 20 cycles,** the same as step 2 with `1`.
4. **Both heads: 20 cycles,** with `standby now all` and `wake all`.
5. **Standby duration.** On both heads, run one cycle with each standby wait: 10 s, 60 s and 5 min. Longer D3 makes a lost link more likely; `retrain_tier` and `retrains` show which path ran.
6. **Idle-timeout path.**
   1. Set the timeout to 1 minute, either with Settings → `display-standby-minutes` = 1 (persisted) or with `display standby minutes 1` (live only).
   2. Leave the machine without input for 70 s. Expect `idle timeout 60s heads=3` and both heads in `standby`.
   3. Wake with an input event through the bridge, if the bridge can inject one, or with `display wake all`.
   4. Repeat 3 times.
   5. Then check inhibition: with a fullscreen game or video holding idle-inhibit, the heads must stay active past the timeout.
7. **Injected link loss: 20 cycles per head.** Run `display unlink 0`, wait about 15 s, and check for `readmit=stable` and `watch_readmits` +1. Repeat for head 1.
8. **Injected HPD: 20 cycles per head.** Run `display hpd 0 low`, wait 5 s, then `display hpd 0 high`, wait about 15 s, and check for `readmit=stable`. Repeat for head 1. Also try the order "both low, head 1 high, head 0 high".
9. **Afterwards.** Set the minutes back to 10, run `display standby status`, and take a frame capture of both heads.

If a head stays dark, collect `display standby status`, `nv-disp link-watch` and the `nv-standby:`, `nv-dp-native:` and `nv-dp-watch:` klog lines before anything else. A reboot is the accepted recovery. The bridge does not depend on the display.

## Caveats

- **The injected KVM events are software-only.** They cannot reproduce the electrical HPD drop, the sink's own power and state changes on a real KVM switch, a monitor re-requesting training 4–5 s after it wakes, or RM's own interrupt handling. They do exercise the driver's recovery logic, which is where head 0's retrain refusal sits. A final attended KVM test with Ian is still needed.
- `hpd low` affects only the driver's view of HPD. `NvAuxSinkDetect` for the perf-hold awake mask still reads the hardware bit.
- Native training writes the SOR drive and pattern registers while GSP-RM is resident. GSP-RM does not poll those registers, and the same registers were trained natively on head 0 in November. If RM reports NOCAT display errors during a native retrain, record them.
- dp-idle (`nv-dp-idle`) and standby must not both be on. Standby skips a head that dp-idle has blanked.
