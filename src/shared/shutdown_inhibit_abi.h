#pragma once
// acquire: optional initial-namespace client PID (0 = self), reason C string.
// release: the positive token returned by acquire. Only its issuer can release.
// mint-peer: accepted AF_UNIX stream fd. Returns an opaque, one-use fd.
// acquire-proxied: proof fd, reason C string, authenticated bus sender PID.
#define BROOK_SYS_SHUTDOWN_INHIBIT 0xB2D
#define BROOK_SHUTDOWN_INHIBIT_ACQUIRE 0u
#define BROOK_SHUTDOWN_INHIBIT_RELEASE 1u
#define BROOK_SHUTDOWN_INHIBIT_MINT_PEER 2u
#define BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED 3u
#define BROOK_SHUTDOWN_INHIBIT_REASON_BYTES 80u
