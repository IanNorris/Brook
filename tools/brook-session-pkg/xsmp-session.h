#pragma once

#include "xsmp-shutdown.h"
#include <sys/types.h>
#include <X11/SM/SMlib.h>

struct xsmp_session;

struct xsmp_connection {
    struct xsmp_session *owner;
    IceConn ice;
    SmsConn sm;
    pid_t pid;
    uint64_t peer;
    uint64_t brook_token;
    bool registered;
    bool initializing;
    bool closed;
};

struct xsmp_session {
    struct xsmp_shutdown shutdown;
    struct xsmp_connection connection[XSMP_CLIENT_LIMIT];
    uint64_t last_peer;
    IceIOErrorHandler previous_io_error;
    uid_t uid;
    bool brook_enabled;
    char brook_attempt[33];
};

bool xsmp_session_initialize(struct xsmp_session *, uid_t uid, char *error, int error_size);
void xsmp_session_destroy(struct xsmp_session *);
bool xsmp_session_accept(struct xsmp_session *, IceListenObj);
bool xsmp_session_process(struct xsmp_connection *);
void xsmp_session_close(struct xsmp_connection *);
bool xsmp_session_begin(struct xsmp_session *, uint64_t generation);
void xsmp_session_dispatch(struct xsmp_session *);

// The desktop service enables this before accepting clients and calls poll
// from its event loop. Host-only adapters can keep using the explicit API.
void xsmp_session_enable_brook(struct xsmp_session *);
bool xsmp_session_poll_brook(struct xsmp_session *);
