#pragma once
// acquire: optional initial-namespace client PID (0 = self), reason C string.
// release: the positive token returned by acquire. Only its issuer can release.
#define BROOK_SYS_SHUTDOWN_INHIBIT 0xB2D
#define BROOK_SHUTDOWN_INHIBIT_ACQUIRE 0u
#define BROOK_SHUTDOWN_INHIBIT_RELEASE 1u
#define BROOK_SHUTDOWN_INHIBIT_REASON_BYTES 80u
