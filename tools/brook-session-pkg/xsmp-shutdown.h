#pragma once

#include <stdbool.h>
#include <stdint.h>

#define XSMP_CLIENT_LIMIT 64

/* Client slots belong to accepted ICE connections. An attempt snapshot holds
 * their incarnations, so closing and reusing a slot cannot reuse a reply. */
enum xsmp_client_state {
    XSMP_VACANT,
    XSMP_WAITING,
    XSMP_WANTS_INTERACTION,
    XSMP_INTERACTING,
    XSMP_WANTS_PHASE2,
    XSMP_PREPARED,
    XSMP_COMPLETE,
};

enum xsmp_attempt_state {
    XSMP_INACTIVE,
    XSMP_PREPARING,
    XSMP_READY,
    XSMP_CANCEL_REQUIRED,
    XSMP_CANCELLED,
    XSMP_COMMITTED,
};

enum xsmp_message {
    XSMP_NO_MESSAGE,
    XSMP_SAVE_YOURSELF,
    XSMP_INTERACT,
    XSMP_SAVE_PHASE2,
    XSMP_SHUTDOWN_CANCELLED,
    XSMP_DIE,
};

struct xsmp_client {
    uint64_t peer;
    enum xsmp_client_state state;
    bool save_sent;
    bool save_pending;
    bool phase2_sent;
};

struct xsmp_shutdown {
    uint64_t generation;
    enum xsmp_attempt_state state;
    struct xsmp_client clients[XSMP_CLIENT_LIMIT];
};

bool xsmp_begin(struct xsmp_shutdown *, uint64_t generation, const uint64_t *peers, unsigned count);
bool xsmp_disconnect(struct xsmp_shutdown *, uint64_t peer);
bool xsmp_interact_request(struct xsmp_shutdown *, uint64_t peer);
bool xsmp_interact_done(struct xsmp_shutdown *, uint64_t peer, bool cancel);
bool xsmp_phase2_request(struct xsmp_shutdown *, uint64_t peer);
bool xsmp_save_done(struct xsmp_shutdown *, uint64_t peer, bool success);
bool xsmp_finish(struct xsmp_shutdown *, uint64_t generation, bool commit);

/* Returns one outbound message at a time. Asynchronous transport dispatches it
 * after this function returns. The session manager must handle send failure as a
 * disconnect of the corresponding peer before asking for another message. */
enum xsmp_message xsmp_next(struct xsmp_shutdown *, uint64_t *peer);
