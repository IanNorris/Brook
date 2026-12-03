# Agent popup chat routing

The robot popup extends the existing taskbar presence indicator. Presence and
the last few operations come from the authenticated bridge session. The
operator's chat uses Mission Control and remains available when no agent is
attached.

## Sending a message

1. Ian enters a draft and chooses Send. The shell hands the draft and a random
   request ID to a small user-session client. The compositor does no network
   I/O and holds no Mission Control secret.
2. The client uses Mission Control HTTPS with Ian's paired device trust.
   Provision the client as a device named for this desktop through Ian's
   existing pairing flow. The client's credential belongs to the user
   session and stays outside the kernel, repo, environment, and command line.
3. The server stores the message in the existing `coordinator` thread with
   `from=ian` and `to=coordinator`. The client cannot choose an agent or
   impersonate one. The Claude coordinator receives it through the same
   Mission Control Coordinator inbox and event stream as other messages.
   Claude reads it using the coordinator identity. No automation executes
   the text.
4. The popup reports **Sending**, **Delivered to Mission Control** after the
   server acknowledges a message ID, and **Read by coordinator** only when
   that identity records a read receipt. On a transport error, the draft
   remains editable. A retry of an uncertain send reuses the request ID.

## Interface and verification

The existing `POST /api/messages` accepts a paired-device submission to
`coordinator`, and the current web UI leaves the inbox available while
retiring its composer. Keep the existing thread, sender and recipient
semantics. Add a device capability limited to the coordinator send and
receipt operations for the native client. The server can record a bounded
idempotency key scoped to that device in the same commit as the message.
Reusing the key with different text is rejected. The device role cannot use
the host agent token, agent status operations or Ian's Drop.

Test on a private Mission Control instance and headless QEMU. Pair the
desktop, send text while no agent is attached, verify one coordinator
message, lose the acknowledgement, retry, and verify that the same message
ID is returned. Test rejection of a different destination, a revoked device
and a mismatched retry. Mark the message read from the coordinator identity
and verify the popup distinguishes delivery and read.

## Coordinator contract

The coordinator confirmed the Mission Control Coordinator inbox as the
destination. It will wait as `mc wait-msg coordinator --from ian` and mark
messages read under the coordinator identity.

The operator issues a scoped code with `mc pair --coordinator-desktop`.
The session client redeems the code at `POST /api/pair` and keeps the returned
`coordinator-desktop` device token in its private user configuration. It
sends only to `POST /api/coordinator-chat`, with the request ID and draft.
`GET /api/coordinator-chat` reports listener activity. Passing the request
ID returns a receipt for that device's message. Listener activity expires
60 seconds after the last accepted heartbeat and goes offline on a clean
disconnect. A receipt remains independent of listener activity.

## Clearwater implementation

The robot is always reachable from the taskbar. The popup uses the same
anchored surface, material, pin and dismissal behavior as other flyouts.
It shows machine state, both lease holders, the current operation, the
expandable machine lease queue, blockers and collapsed recent activity.
The separate Agents section shows up to four working agents with their
current task and elapsed time. **Up next** lists up to three Ready tasks
and their owners in Work queue order. The paired route
returns only names, titles, timestamps for elapsed time and counts. A decision link opens the decision in the operator’s browser. Guest bridge presence supplies
the same panel when Mission Control activity is unavailable.

Clearwater launches `/nix/profile/bin/brook-coordinator-chat session` as a
desktop-user child. It exchanges bounded activity, listener and receipt
data with its parent shell through two Clearwater calls. Only that
registered shell's desktop-user child can use the exchange. The helper
keeps the scoped device credential in the existing private user config.
It reads the machine via `GET /api/relay/robot`; Mission Control resolves
the paired device name to a single configured machine. The helper can
send only a locally submitted draft. Synthetic bridge input cannot submit
messages. The Clearwater text editor supports 256 printable ASCII
characters. An unconfirmed retry keeps its request ID if the text is
unchanged.

`GET /api/coordinator-chat/thread` returns the latest 12 messages exchanged
between Ian and Coordinator, read state and the unread count. Text previews
are limited to 512 bytes. The native panel shows them newest-first from the
bottom and scrolls into the older preview rows. The compositor acknowledges
the exact inbound reply IDs rendered in the visible popup after a brief
dwell. Hidden and clipped messages and concurrent arrivals keep their
unread status. Delivery and read ticks under the
last sent message refer to Mission Control persistence and Coordinator’s
read receipt respectively.

The kernel and CWSHELL both use wire version 26. Include the updated
`brook-coordinator-chat` package in the software profile. Use the host
extension with the scoped thread and board feed for the full panel. The
earlier companion still supports sending and checking each send receipt.
Provision the desktop with `mc pair --coordinator-desktop`, then add the
exact paired device name and intended machine to `robot_devices` in the
broker config. Use `mc wait-msg coordinator --from ian --forever` from
the coordinator console. A finite timeout exits 124 without printing a
message. A missing device binding affects the activity feed only.
