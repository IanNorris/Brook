# Glass vblank clock during a boot

Use the guarded hardware bridge command `nv-disp vblank-clock on|off|status` on
an image using the NVIDIA Glass display path. Status includes the requested
mode, any transient override, the request epoch, boot waylandd incarnation,
renderer attachment and display generation. A request stays pending until
waylandd rearms its callback timer and acknowledges that request. An On request
may remain pending while no fresh head-0 flip has been measured. Use a window
animation or drag to produce a flip when testing it.

The override lasts for the current boot. Settings and the boot feature store
continue to use the existing reboot-scoped `nv-glass-vblank-clock` feature.
The control does not change the saved request, feature trial or image defaults.

## Tagged op 50

The handoff call still uses operation 50. All zero trailing arguments retain
the original 24-byte phase layout and boot-only behavior. With `a=1` and
`c=d=0`, `b=0` copies out a 56-byte query and `b=1` takes that exact
record as an acknowledgment. The record has three 64-bit values for the
epoch, renderer attachment and display generation, two 32-bit values for
state and zero reserved bits, and the original 24-byte phase. The phase is
present only in Ready. States are Off (0), Waiting (1), Ready (2), and Busy
(3). Busy means the kernel could not acquire the measurement lock on that
query. During Busy the consumer can temporarily reuse a fresh sample from
the same epoch, attachment and display. Waiting clears the phase.

Only the native WAYLANDD service started directly from an admitted INIT.RC
receives the kernel pin. The tag also checks the current process's original
namespace and root. Forked, re-executed and later interactive launches
cannot inherit or mint the pin. Acknowledgment checks the current pin, epoch,
attachment and display, plus the last successfully copied record. A stale
or failed copy cannot acknowledge a new request. Detach, reattach and
display generation changes invalidate earlier acknowledgments. A renderer
reattachment has a fresh identity even when its process has not changed.

A new kernel with an old waylandd continues using the untagged boot path.
The bridge can show a transient request as pending in this combination
because the old service cannot consume or acknowledge it. A new waylandd on
an old kernel tries the legacy path only on the first tagged query's EINVAL.
ENOSYS, an unavailable display backend, or a missing boot service pin stop
the initial probe. Typed copy failure or temporary provider churn never
trigger a downgrade. Off and Waiting poll at intervals of at least 100 ms.
An active measured phase can be queried at each callback.

The first observation after an epoch, renderer attachment or display
generation changes requires a fresh hardware flip. Off clears the user's
measured phase and absolute Glass deadline, then returns to free-run pacing.
On selects a new measured phase with a half-period minimum from the last
callback. Missed slots are discarded. The acknowledgment follows a
successful timer rearm for either mode.

## Acceptance

- Run the host clock-control test and the waylandd Xwayland pacing test.
  Check the unchanged legacy layout, unsupported and mixed ABI behavior,
  Off/On, rapid reversal, stale receipts, copy failure, unpinned callers,
  renderer reattachment, display changes and temporary measurement contention.
- On a paired test boot, run `status`, `on`, `off`, then `on` during a
  sustained window animation. Correlate every acknowledged epoch with
  waylandd's frame clock status and stamped callback deadlines. Verify no
  old deadline survives Off and reacquisition does not cause a callback burst.
- Repeat with the renderer recovering and with a display generation change.
  Confirm the request shows pending until the current display is paced.
  Exercise ordinary hardware bridge authorization before enabling either mode.
- Boot the older waylandd and newer kernel, and the newer waylandd and older
  kernel, to verify the boot-only fallback. A private GOP or non-NVIDIA guest
  can exercise the unsupported path. A positive Ready test needs actual
  NVIDIA Glass head-0 flips or a separately documented measurement fixture.
