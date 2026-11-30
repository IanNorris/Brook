# Clearwater notifications

Application and system notices share the top-right stack on the primary
display. Each stack shows up to three cards, with room limited by the output
height. Critical notices take priority. System notices take precedence over
application notices at the same severity. A modal restart prompt retains
its own confirmation UI.

The list icon beside the clock opens **Notifications**. The panel keeps
recent notices after dismissal, expiration, or action. Scroll to see older
entries. System history belongs to the kernel and survives a Clearwater
restart. Application history belongs to the D-Bus session worker. The history
is bounded and starts fresh across guest boots.

## Application API

Clearwater owns `org.freedesktop.Notifications` on the session bus. Apps can
use Notify, CloseNotification, GetCapabilities and GetServerInformation.
Clearwater accepts the urgency hint and supports replacement and action
signals. It renders notification text as plain text. The standard sender
identity scopes replacements and the action route. A replacement keeps its
D-Bus ID and receives a fresh presentation revision, so a queued click on an
older card is discarded. [Desktop Notifications Specification](https://specifications.freedesktop.org/notification/latest/)

A Flatpak with an existing permission for this bus name can use the same API
through its D-Bus proxy. The Notification portal for apps that use only
`org.freedesktop.portal.Desktop` is a separate integration.

## System API

Kernel components call `SystemNoticePublish` with a stable condition key,
severity, text, up to three labelled actions, and an optional timeout in
milliseconds. Zero keeps the notice until an action or producer resolution.
`SystemNoticeResolve` withdraws a pending condition when the producer observes
recovery. A duplicate pending notification with unchanged content retains its
ID and expiry. Updated content gets a new ID. Callbacks execute outside the
queue lock and should pass long work to the existing service.

Host-root services can post through Clearwater shell syscall `0xB24`,
operation `SystemNoticePost`, with exchange zero and `ShellSystemNotice` as
the payload. Provide a nonzero key below bit 31, a severity, a zero incoming
notice ID and the exact payload size. A positive return is the notification
ID. Query it using `SystemNoticeQuery`, with the ID as exchange and
`ShellSystemNoticeResult` as output. Results include pending, dismissed,
producer-resolved, expired, and a zero-based action index. The kernel console
command `notifications` lists the retained system history.

A checked update restart uses **Restart now** and **Later**. Signed profile
updates announce successful activation or rollback after publication. The
Glass supervisor uses a restricted notice event for permanent fallback. A
background storage check posts a low-space condition on writable ext2. Agent
messages post a generic reminder to open the panel.

The existing Dell OSTP producer at `a8ac0365` uses the same warning API and
checked restart coordinator. Its **Later** action leaves the restart taskbar
entry available. The same layout sends this notice to the primary display.

## Build and verify

Add `--brook-notifications` to the RTX desktop set to embed
`/etc/brook-notifications` and enable the stack, new system notices, and
history tray. Without the marker the original single application toast,
taskbar, and restart prompt remain active.

Both variants use shell wire 18. The RTX set builder builds and embeds
`CWSHELL.ELF` from the same checkout for every desktop set. Kernel-only
staging must carry the matching shell. Rebuild the Glass supervisor and
stage-profile helper when testing their system notice hooks.

In a disposable guest, post a root system notice and two application notices
through D-Bus. Check their order and placement, choose **Later** and query the
system result, then let the application notices expire and open the tray
history. On Dell, use the same check with the OSTP deferred notice and the
matching shell. Cancel any checked restart that was requested for an action
test.
