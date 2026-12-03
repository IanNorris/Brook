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

## Coordinator decision

Confirm that the coordinator will consume the existing Mission Control
Coordinator inbox for desktop chat. The shell chat client and server change
wait for this decision. Host presence and the status/activity popup can be
implemented independently.
