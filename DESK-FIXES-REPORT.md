# RTX desk fixes, 5 Dec (branch claude/rtx-desk-fixes-5dec, base 0fa29ec75)

Five bugs Ian reported on 5 Dec: four are fixed and one (popups on monitor 2)
still needs evidence. No hardware, debug bridge or deploys were used. Kernel
(NV_GSP + NV_DISPLAY + MULTI_OUTPUT, Release) builds; the host tests are listed below.
The dock tab drawing (chrome_shell.cpp) is also linked into the Clearwater
shell, so rebuild `tools/clearwater-shell-pkg` together with the kernel.

## 1. Restart prompt pinned to monitor 1 (fixed)

**Root cause.** `CaptureShellFrame` (compositor.cpp, previously ~2378) computed the
prompt in `primary = ShellViewOf(outputs,0)` and appended it only to that view.
Presses were routed with the primary view (`WmRestartPromptPress(dockX, dockY,
dv...)`), notifications also used the primary (`WmNotificationSurface(primary…)`
and `WmNotificationPointer(dx,dy,dv…)`), and the prompt had no keyboard handling.

**Fix.**
- *Countdown (modal):* `restart_modal_layout.h` (new) gives one view per
  enabled output. Each view has the common size (the smallest output's width and
  height) and is centred on its output, so the shell service's single
  display list draws identically on every output, including a dark or
  differently sized one. The rest of each output is covered by a scrim: up to
  four bands (the output minus the prompt), because shell surfaces share one
  pixel layer that needs disjoint rectangles. The scrim is a new kernel-drawn
  `WmShellSurfaceKind::RestartScrim`: black at 40 % with Glass material
  (backdrop blur) when `CompositorGlassActive && CompositorMaterialBlur &&
  CompositorBackendBlurActive`, otherwise black at 55 %, dim only. Its record
  is flush, has no shadow and is never marked opaque (`WmShellSurfaceRecord`,
  `RasterShellLayer`). While the prompt is modal, the prompt and scrim are the
  only shell surfaces. Every pointer event counts as an overlay, so clients
  never see it, and a press beside the prompt does nothing.
- *Keyboard:* `WmRestartPromptKey` (window.cpp) is called in
  `CompositorInputWM` before global shortcuts and takes every key press while
  the prompt is up:
  - Enter or Space activates the focused action. It is ignored for the first
    750 ms, so someone who is typing when the prompt appears cannot answer it
    by accident.
  - Esc means "Not now" (the close button).
  - Tab and the Left/Right arrows move the focus.

  Focus starts on "Restart now" / "Keep testing". It is drawn as that button's
  hover state and follows the pointer. Key releases still reach clients.
- *Restart pending (non-urgent):* restarts of every reason now publish the
  system notice ("Restart needed", Restart now / Later); previously agent
  restarts did not. System notifications, and the pending-restart taskbar
  menu, now appear on the shell output (`owner`) instead of output 0, with
  pointer routing in the shell view.

**Tests.** `test_display_output` `TestRestartModal`: views on equal, mixed and
dark outputs; the view under the pointer; scrim bands that tile the output
minus the prompt, disjoint, including edge cases. Interactive behaviour
(blur, keys) has no host test.

**Verify on the desk.** Request a restart with a short timeout (60 s
default; `/etc/restart-prompt-seconds`).
- The prompt appears centred on **both** monitors.
- Everything else is dimmed and blurred, and the taskbars are hidden under the scrim.
- Turn monitor 1 off: the prompt is still on monitor 2.
- Tab or the arrows move the highlight. Enter (after about 1 s) restarts.
  Esc means Not now.
- Clicks beside the prompt do nothing.
- After Not now, the "Restart needed" toast and the taskbar restart menu
  appear on the shell output (the monitor whose taskbar you last used).

## 2. Context menus and popups misplaced on monitor 2 (not fixed: needs evidence)

What I checked:
- Wayland `xdg_popup` placement: waylandd `positioner_compute_geometry` then
  `popup_apply_position` then `WM_MOVE_RELATIVE` (syscall_brook_wm.cpp:991), then
  `WmMoveWindowRelativeToParent` (window.cpp ~1900). This is parent-relative
  throughout, with no output-0 coordinates, and waylandd applies no constraint.
  `MoveWindowLocked`'s `DockKeepOutLocked` correctly skips windows off output 0.
- Pointer input is window-local int16, so it does not depend on the monitor.
- The 0fa29ec7 logs contain popups only for a parent on monitor 1.

Candidates that do depend on the monitor:
- (a) Output 2's per-output `scale_percent` differs from the primary's
  `g_output_scale120` (waylandd `output_scale120`). Clients would then compute
  anchors at a different scale from the one waylandd uses to convert
  `popup_x`.
- (b) For X11 (Qalculate was run as X11 in the trial), GTK3 clamps menus to
  the RandR monitor or workarea that Xwayland reports. If Xwayland sees only
  output 0, or sees output 2 with a different geometry, the menu is clamped
  onto monitor 1. That is "wrong monitor" exactly.
- (c) An offset from the parent's window geometry (CSD shadow) that the kernel
  ignores. This would be small and not specific to monitor 2.

**Evidence needed.** With Files and Qalculate on monitor 2, right-click once,
then collect:
- the waylandd lines `xdg_surface.get_popup … at (x,y)`,
  `WM_MOVE_RELATIVE …` and `trace ptr wm=… scale=…` (input trace on);
- the bridge window list (parent and popup x/y);
- `WM_GET_OUTPUTS` (`scale_percent` per output);
- for Qalc, `xrandr --listmonitors` inside the session.

That separates a wrong anchor from the client, a scale mismatch, and an X11
monitor clamp.

## 3. Dock snap catches cross-monitor drags (fixed)

**Root cause.** wm_shell_dock.inc `DockDropZoneLocked` (previously around line 96): for a
right-edge dock the shut-dock zone was `mx >= primaryWidth - 28`, with no
upper bound. With monitor 2 to the right, the seam and all of monitor 2 docked
a dragged window.

**Fix.** The new `OutputOuterEdgeBand` (display_output.h) puts the zone in the
band inside the primary's edge, and only where no other enabled output
continues past that edge at the pointer's row. Coordinates are primary-local,
which also corrects the open-sidebar test.

**Tests.**
- `test_display_output` `TestOuterEdges`: side-by-side outputs, a shorter
  neighbour, the primary on the right, a disabled output.
- `test_window_surfaces`: with a second output, dragging across the seam or
  on monitor 2 never docks; the outer left edge still docks; below a shorter
  neighbour the edge is outer.

**Verify.** With the dock on the right (the seam side), drag a window from
monitor 1 to monitor 2 and back: no "Send to dock" chip. Drag to monitor 1's
outer (left) edge with the dock set to the left: the chip appears and
releasing docks the window.

## 4. Dock pull-out tab almost invisible (fixed)

**Root cause.** chrome_shell.cpp `ChromeBuildDock` drew the shut tab as a 5 px
flat quad in the taskbar colour with a muted 2 px grip, which matched the dark
wallpaper.

**Fix.**
- Size: 8 × 120 logical px (`ChromeDockMetrics::Tab`).
- Shape: an opaque pill flush with the screen edge, rounded on the desktop
  side only.
- Contrast: a `mutedText` rim and an `accent` grip 40 px tall.
- Hover: filled with `accent` and the grip drawn in `onAccent`. The dock model
  now carries the pointer over the tab (`WmCaptureDock`).
- Palette tokens only.

**Tests.** Updated goldens `{glass-100,glass-200,opaque-dark-100}-dock-tab`
and new `*-dock-tab-hover` goldens (`test_chrome_goldens`), plus
`test_window_surfaces` tab geometry.

**Verify.** Shut the dock with entries: a clearly visible accent-gripped tab
sits on the screen edge, and it turns accent-filled when hovered. Clicking it
opens the dock.

## 5. Dragging the top edge moves instead of resizing (fixed)

**Root cause.** In compositor.cpp `CompositorHandleMouseWM`, on a press, a
May workaround started a *kernel* window move for any press in the top 36 px
(unscaled) of any client-decorated window. GTK CSD windows (Files) have their
top resize edge in that band, inside the shadow margin. GTK's own
`xdg_toplevel.resize` arrived after the move had begun, and the motion handler
checks `g_wmDragging` before `g_wmResizing`, so the window moved. The same
block also stole presses on the first rows of popup menus. Server-side frames
were not affected: `ChromeFrameLayout` lists the resize zones ahead of the
drag zone.

**Fix.** Removed the workaround. Every such window is hosted by waylandd,
whose clients move and resize themselves (xdg_toplevel.move/resize,
`_NET_WM_MOVERESIZE`, caption overlay). Also, `CompositorBeginWindowResize`
now cancels a move begun for the same gesture. The trade-off is that a
Wayland client that negotiates no decoration and draws no title bar of its
own can no longer be dragged by its top 36 px; no current app relies on this.

**Tests.** No host harness covers the compositor press path. The SSD hit
order is already covered by `test_chrome_layout`.

**Verify.**
- Files (GTK4, CSD): dragging the top edge resizes, and dragging the
  header bar still moves.
- A server-side-decorated app (Mousepad, with GTK_CSD=0): dragging the top
  border resizes.
- Menus: clicking the first item of a context menu activates it.

## Host test results
I ran `ctest -LE stress` (509 tests) after the last change. Everything passed
except the following, none of them caused by this branch:
- `test_syscall_user_memory` does not link: it has an undefined
  `SchedulerGetTaskAffinity`, scheduler code this branch does not touch.
- `test_brook_profile` fails a Nix derivation pin in
  `nix/hardware-network-packages.nix`. That pin depends only on Nix inputs,
  which this branch does not change.
- `test_krwlock_cleanup` aborted once under `-j8` and passed when re-run.

`test_gpu_capture_queue` needed stubs for the two new WM functions (added).
The kernel `ninja -C build/kernel` (Release, NV_GSP, NV_DISPLAY,
MULTI_OUTPUT) builds with no warnings. I did not run a QEMU visual check.

## Commits
See `git log 0fa29ec75..`. There is one commit per bug: 5, 3, 4, 1, then this
report.
