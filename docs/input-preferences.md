# Input preferences

Settings saves these preferences under `[Desktop]` in
`/data/home/.config/brook/settings.ini`. The cursor settings take effect
when applied. The keyboard layout takes effect after a restart.

- `keyboard_layout=gb` selects UK English. `keyboard_layout=us` selects US
  English. The Dell and RTX image builders expose `--keyboard-layout gb|us`
  and default to GB. Images without a layout marker default to US.
- `cursor_size=24`, `32`, `48` or `64` sets the nominal cursor size.
  Brook bakes the built-in arrow, resize arrows, dock grip and busy indicator
  from vector outlines at build time. The compositor picks the smallest
  variant at least as large as the requested physical size, then filters down
  for fractional scales. The hardware cursor accepts images up to 64 pixels
  per side. Larger images use software or Glass composition.
- New applications receive the current `XCURSOR_SIZE`. Existing applications
  can keep their cursor until their toolkit submits a new one. Wayland
  passes through buffers that already match the output geometry and samples
  buffers that need a scale, viewport or transform. The bundled Adwaita
  cursor files have 48 and 72 px entries for the common shapes.
- `cursor_locator=1` shows an expanding ring on the first motion after
  ten seconds of inactivity. Set it to `0` to disable it. The pointer
  starts in the centre of the primary display and returns there if a
  layout change leaves it outside all enabled displays.

## Trace pointer startup

Boot with the pointer attached as it normally is. As soon as the desktop
appears, move the mouse over a Wayland app. Read the serial log or retrieve
current kernel log pages with `hw_logs` beginning at cursor 0. Keep the lines
starting with `BOOT_POINTER` and `BOOT_TIMING`. The same lines enter the ring
used by lastlog. After a reboot, retrieve the saved prior log using
`lastlog previous OFFSET COUNT` in chunks of at most 4096 bytes.

The `kernel_ms` fields use the same kernel-entry TSC origin as
`BOOT_TIMING`. The `tick_ms` fallback is the APIC boot tick. USB lines carry
the xHCI controller, port path and USB vendor/product IDs in decimal. Event
types are 2 for motion, 3–4 for buttons, 5 for scroll and 6 for relative
motion. The cursor marker records the first visible cursor supplied to the
compositor or renderer and the eligibility condition that changed. The
Wayland marker records queueing the first event to a client with a pointer
resource. Compare its timestamp with the client's own receipt when needed.

On xHCI, match the `usb_*` lines by controller and port. Once the endpoint
is queued, the lines also include its slot and endpoint address. Keep these
lines and the `ingress` and `wm` lines from the same boot.

- `usb_enumerated`, `usb_queued` and `usb_bound` show discovery, the first
  interrupt-IN doorbell and the end of bind. The queue line includes the
  outcome of SET_PROTOCOL, the device speed, transaction-translator slot
  and port, descriptor bInterval, and programmed service interval in µs.
- `usb_complete` records when Brook first drains a matching transfer event.
  It includes the xHCI completion code and residual length. Completed length
  is reported for success (1) and short packet (13) with a valid residual.
- `usb_rearm` records when Brook rings the doorbell for the next transfer.
  A transfer error ends the endpoint and does not rearm it.
- `usb_report` records the first boot-format report with motion, wheel
  movement, or button activity. `usb_ignored` records the first rejected
  completion, idle report, suppressed shared-button transition or input
  queue overflow. It may be absent if the endpoint has none.

Brook stamps these events at the xHCI driver and prints them later from the
compositor thread. A gap before `usb_complete` includes the time the device
spent waiting to produce a report and any delay draining the transfer event.
