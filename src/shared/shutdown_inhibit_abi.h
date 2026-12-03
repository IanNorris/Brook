#pragma once
#include <stdint.h>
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

// Restricted to the init-assigned XSMP service. Register takes an accepted
// AF_UNIX stream, unregister takes its token, poll writes the structure below,
// and reply takes a disposition and the existing checked-shutdown request ID.
#define BROOK_SHUTDOWN_XSMP_REGISTER 4u
#define BROOK_SHUTDOWN_XSMP_UNREGISTER 5u
#define BROOK_SHUTDOWN_XSMP_POLL 6u
#define BROOK_SHUTDOWN_XSMP_REPLY 7u
#define BROOK_SHUTDOWN_XSMP_IDLE 0u
#define BROOK_SHUTDOWN_XSMP_PREPARE 1u
#define BROOK_SHUTDOWN_XSMP_COMMIT 2u
#define BROOK_SHUTDOWN_XSMP_PREPARED 1u
#define BROOK_SHUTDOWN_XSMP_VETO 2u
#define BROOK_SHUTDOWN_XSMP_DELIVERED 3u
#define BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT 4u

struct brook_shutdown_xsmp_request {
    char id[33];
    uint8_t action;
    uint8_t restart;
    uint8_t reserved;
};
