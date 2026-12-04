# RTX fullscreen direct scanout

`nv-glass-direct-scanout` defaults off. It applies to the resident TU104
display presenter. Keep `nv-drm-sysmem-userd=off` for the comparison.
Enable `nv-glass-regional-draw` for the two-head trial. For a comparison
against ordinary composition, keep `nv-glass-fullscreen-copy=off` in both arms.

The direct path selects a focused, opaque, uncropped fullscreen XR24 offer
with a successfully completed producer fence. The kernel accepts a
non-mappable VRAM BO with pitch layout or the supported uncompressed Turing
block-linear modifier. It validates the complete byte footprint and sets the
window's scanout address to the BO. An independent regional handoff draws
and presents the sibling head when it is damaged. Overlays or a software
cursor over the client restore the full composition path. A root frame
capture temporarily requires composition so the normal readback can run.

The two optional client DMA contexts use the framebuffer size register.
They are installed alongside the console context for both windows
before the window channels are enabled. C57E uses the block height in
SET_STORAGE and horizontal GOBs in the planar pitch field. GV100's DMA
object uses its separate block-kind bit. [NVIDIA C57E class](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/src/common/sdk/nvidia/inc/class/clc57e.h) · [Nouveau framebuffer layout](https://github.com/torvalds/linux/blob/v6.18/drivers/gpu/drm/nouveau/dispnv50/wndw.c#L270-L297) · [GV100 context DMA](https://github.com/torvalds/linux/blob/v6.18/drivers/gpu/drm/nouveau/nvkm/engine/dma/usergv100.c#L64-L116)

The provider receives PRESENTED after a confirmed LOADV. A BO stays held
while queued, armed, front or retired, including one extra LOADV after
replacement. An uncertain restore keeps the involved BOs pinned and stops
direct admission on that head. Switching back to composition repaints the
full frame once to repair the retained renderer output.

## Attended RTX checklist

1. Boot the candidate with the flag off. Verify the pre-trial root and PREV,
   two correct 4K outputs, regular Glass renders, and existing output capture.
2. Stage the flag on, keeping the same aq-i build and BG3 save, graphics
   settings and window layout. On boot verify the matching renderer
   reached `phase=on` using the authenticated status command below. Confirm BG3's XR24 block-linear offer and
   that the kernel's `stats_fullscreen_copy.scanouts` grows on the game head
   while `copies` and `block_copies` stay flat there. Compare rates with
   `/tmp/brook-desktop-stats.json` `fullscreen_copy.scanned`.
3. Keep a visible changing window or taskbar meter on the sibling head.
   Verify sibling progress and continue checking that the game head scans
   out without a copy. Verify no partial repaint or stale pixels when a
   software cursor enters, a popup covers the game, the game loses focus,
   the output changes, or the renderer restarts. Check root frame capture
   and that it returns live pixels through the composited fallback.
4. Keep aq-i breadcrumbs enabled in matched 30-second settled Withers
   windows with direct scanout off, on, then off. Collect the `~16 ms` and `~18 ms` modes of the long job and
   the gap location, FPS, p50/p95 and ≥60 ms frame fraction. The prior
   two-head fullscreen-copy trial admitted 6.6% and saw the long mode in
   64% of frames. Cross-check the GPU decision against the new scanout and
   CE counters, display exceptions, LOADV failure and underflows.
5. Before returning to a prior build, remove the trial's new feature key
   while still booted into the candidate. An older feature registry can
   decline records containing keys it has never seen.

## Same-boot scanout A/B

Provision the scanout contexts at boot with the existing
`nv-glass-direct-scanout=on` feature. Its default is still Off. On a supported
matched kernel and VKRENDER, the first authenticated renderer that negotiates
the policy enables direct scanout for its current display. An older VKRENDER
under the new kernel continues ordinary composition. The new VKRENDER under
an older kernel also continues ordinary composition. Pair the kernel and
renderer from the same tree. This port uses handoff operations 64–69.
`NV_REARM_READY` stays at 53. The earlier prototype's operations 54–58
remain unused.

The authenticated bridge commands are:

```text
bridge hardware nv-aux direct-scanout status
bridge hardware nv-aux direct-scanout off
bridge hardware nv-aux direct-scanout on
```

These commands leave the persisted feature record untouched. Busy (`errno=11`)
means retry. On requires the boot contexts and a matching attached renderer.
Off closes the publisher gate immediately. If direct buffers have been
submitted, the intermediate phase is `draining`. VKRENDER then draws a fresh
full desktop with no retained baseline and submits it with the drain generation.
A regional repair, stale generation or fullscreen copy cannot satisfy the
drain. The kernel waits for confirmed LOADV of the replacement on each affected
head, releases old scanout holds using the existing retirement rules, and
only then reports `off`. The masks describe physical heads.
`replaced_and_retired_heads` must equal `affected_heads`, with zero
`held_heads`, before starting the Off sample.

Wait no more than two seconds of kernel monotonic time for a drain. `uncertain`
is terminal for toggling within the boot and retains the usual ownership
rules. Renderer loss, display generation change, affected head loss, or
unconfirmed replacement can cause it. If that happens, record state and
display diagnostics and end the A/B. There is no forced buffer retirement or
automatic rearm.

For the attended trial, hold scene, settings, flags, and capture conditions
fixed. Before measuring, save initial `status` and confirm the game head is
actually being scanned out and the other head visibly updates. Run On → Off →
On within the same boot, collecting status and the per-head scanout, flip,
underflow and CE counters around each arm. Check that scanouts stop once Off
is requested, that both screens stay current through transition, and that
the On arm resumes direct admission. Sample the existing aq-i GPU span and
frame cadence only during settled phases. Restore the initial observed phase
only after positive readback. Settings integration needs an asynchronous
pending/applied transaction with renderer and hardware acknowledgments if
this prototype is exposed through the shared feature registry. The existing
boot feature remains a reboot setting. A physical TU104 test needs a matched
kernel and repinned VKRENDER/profile with working C57E/LOADV and PRIME paths.
GOP, VirGL and Venus do not exercise these NVIDIA display channels.
