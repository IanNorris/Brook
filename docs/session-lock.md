# Brook session lock

The kernel owns the lock state for the current desktop session. Super+L is
handled before the window manager delivers the key. While locked, the kernel
renders a full-output lock screen, consumes physical seat input, suppresses
the hardware cursor and excludes the desktop renderers and capture leases.
The lock survives a restart of Clearwater, waylandd, Xwayland or Glass.

Wayland session-lock is an appropriate client protocol for a future trusted
lock UI. Current Brook scanout can also be driven by the kernel, Glass and
direct display leases outside waylandd. The first implementation uses a
kernel-rendered Clearwater screen so its display and input stay with the
authority that can fence those paths.

The first password source is an optional, boot-provisioned
`/etc/session-lock.argon2` verifier. Read it once before launching desktop
services. An absent verifier allows local confirmation without a password.
A malformed verifier fails closed. The binary record stores an Argon2id
version, a fresh 16-byte salt and a 32-byte verifier. Derivation uses 64 MiB,
three passes and one lane, with one worker and bounded attempts. Verification
uses Monocypher's constant-time comparison. The trusted UI accepts printable
ASCII directly from the local seat and clears entered text after submission.
An enrollment UI and authenticated live password replacement can build on
the same record format separately.

On an operator-authenticated v3 bridge, `bridge hardware lock-status` reports
the kernel state, and `bridge hardware unlock` dismisses the session lock
and writes a kernel audit record. With `--brook-notifications`, it also shows
a short system notice. Bridge
injection never types into the password field. Existing debug operators have
system maintenance authority, including access to root jobs. The lock
restricts interactive presentation and capture. Powered-off media,
application-owned memory and already-exported pixels are outside its scope.

Test the password verifier and retry state on the host. Use a disposable
QEMU boot with its own verifier and operator key to exercise the physical
seat path, an authenticated operator dismissal, lock-screen capture,
input fencing, and service restart while locked. Validate real direct
scanout and both RTX heads before enabling lock on idle.

## Trial set

Build an RTX desktop set with `--session-lock`, and add
`--brook-notifications` to trial the unlock toast. Both variants embed the
matching wire-18 Clearwater shell. For a password-protected
trial, use `scripts/make_session_lock_record.py` from a private terminal with
`argon2-cffi` available, then pass the resulting file as
`--session-lock-record`. Keep the verifier and trial set private, and rebuild
the xHCI module with the kernel. A set with a password verifier provides an
offline guessing target. Use a distinct, strong lock password.

Use Super+L at the local seat. For an operator test, use the pinned v3 session's
`hw_lock_status` and `hw_unlock`. While locked, full-screen captures contain
the lock UI and window captures are refused. Host input checks lock status
before sending a burst and stops if the guest locks during the burst. Unlock
requests are applied by the compositor, so confirm the resulting status before
sending input. The notice uses Clearwater's ordinary notification placement.

Opting in disallows raw GOP framebuffer mmap and the legacy kernel backbuffer
mapping for the duration of that boot, which keeps previously issued mappings
from bypassing the lock. Application-private framebuffer mappings still work.
The experimental Intel direct-client scanout path is unavailable on that boot.
Normal applications, their backing buffers and their devices remain otherwise
live. The lock screen uses darkened wallpaper. Settings enrollment, an idle
trigger, and native GPU scanout acceptance are follow-ups.
