# Clearwater shell registration

Wire 31 requires an exact layout handshake. Ship CWSHELL and CWSUP
with the kernel from the same source. Older wire-30 kernels and shells
continue to use their original pairing.

The service syscall is 0xB24. Its Register operation (0) takes six
64-bit arguments in the usual x86-64 Linux syscall registers.

| Argument | Register | Value |
| --- | --- | --- |
| Operation | rdi | Register (0) |
| Exchange | rsi | 0 |
| Payload | rdx | 0 |
| Wire version | r10 | 31 |
| Snapshot bytes | r8 | Shell's compiled `sizeof(ShellSnapshot)` |
| Feature rows | r9 | Shell's compiled `features::kFlagCount` |

Register transfers only scalars. Receive and Present still check their
exact object sizes. The last two arguments remain zero for other
operations. The kernel compares the version, snapshot size and row
count before publishing the shell owner, without reading a user
pointer. The kernel returns EPROTO for an incompatible offer and
logs the offered and expected fields to serial once per mismatch
category in each boot.

An older shell's Register fails before it can request a snapshot. A
new shell asking an older kernel to register sees the earlier ABI's
EINVAL rejection. CWSHELL emits one compatibility diagnostic and
exits with status 78 for a permanent handshake failure. The matched
CWSUP exits instead of repeatedly spawning that binary. Owner-busy
registration and ordinary shell crashes retain their existing retry
paths. An older CWSUP can continue retrying an incompatible shell
because it does not assign special meaning to exit status 78.

The direct-scanout registry added one row while the old wire version
remained 30. The d3int9 ship pair had 46 rows and a 445520-byte
snapshot. The port has 47 rows and a 445584-byte snapshot. On the
mixed wire-30 pair, Register succeeded and Receive rejected the
size. On wire 31 this mismatch is rejected at registration.
