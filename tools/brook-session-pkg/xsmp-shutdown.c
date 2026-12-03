#include "xsmp-shutdown.h"

#include <stddef.h>

static struct xsmp_client *client_for(struct xsmp_shutdown *shutdown, uint64_t peer)
{
    for (unsigned i = 0; peer && i < XSMP_CLIENT_LIMIT; ++i)
        if (shutdown->clients[i].peer == peer)
            return &shutdown->clients[i];
    return NULL;
}

static struct xsmp_client *saving_client(struct xsmp_shutdown *shutdown, uint64_t peer)
{
    struct xsmp_client *client = client_for(shutdown, peer);
    return shutdown->state == XSMP_PREPARING && client && client->save_sent ? client : NULL;
}

static void check_ready(struct xsmp_shutdown *shutdown)
{
    if (shutdown->state != XSMP_PREPARING)
        return;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
        const struct xsmp_client *client = &shutdown->clients[i];
        if (client->peer && client->state != XSMP_PREPARED)
            return;
    }
    shutdown->state = XSMP_READY;
}

static bool notifications_pending(const struct xsmp_shutdown *shutdown)
{
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
        const struct xsmp_client *client = &shutdown->clients[i];
        if (client->peer && client->save_sent &&
            (client->state != XSMP_COMPLETE || client->save_pending))
            return true;
    }
    return false;
}

bool xsmp_begin(struct xsmp_shutdown *shutdown, uint64_t generation,
                const uint64_t *peers, unsigned count)
{
    if (!generation || generation <= shutdown->generation || count > XSMP_CLIENT_LIMIT)
        return false;
    if (shutdown->state != XSMP_INACTIVE &&
        ((shutdown->state != XSMP_CANCELLED && shutdown->state != XSMP_COMMITTED) ||
         notifications_pending(shutdown)))
        return false;

    struct xsmp_shutdown next = {.generation = generation, .state = XSMP_PREPARING};
    for (unsigned i = 0; i < count; ++i) {
        if (!peers[i] || client_for(&next, peers[i]))
            return false;
        next.clients[i] = (struct xsmp_client){.peer = peers[i], .state = XSMP_WAITING};
    }
    *shutdown = next;
    check_ready(shutdown);
    return true;
}

bool xsmp_disconnect(struct xsmp_shutdown *shutdown, uint64_t peer)
{
    struct xsmp_client *client = client_for(shutdown, peer);
    if (!client)
        return false;
    *client = (struct xsmp_client){0};
    check_ready(shutdown);
    return true;
}

bool xsmp_interact_request(struct xsmp_shutdown *shutdown, uint64_t peer)
{
    struct xsmp_client *client = saving_client(shutdown, peer);
    if (!client || client->state != XSMP_WAITING)
        return false;
    client->state = XSMP_WANTS_INTERACTION;
    return true;
}

bool xsmp_interact_done(struct xsmp_shutdown *shutdown, uint64_t peer, bool cancel)
{
    struct xsmp_client *client = saving_client(shutdown, peer);
    if (!client || client->state != XSMP_INTERACTING)
        return false;
    client->state = XSMP_WAITING;
    if (cancel)
        shutdown->state = XSMP_CANCEL_REQUIRED;
    return true;
}

bool xsmp_phase2_request(struct xsmp_shutdown *shutdown, uint64_t peer)
{
    struct xsmp_client *client = saving_client(shutdown, peer);
    if (!client || client->state != XSMP_WAITING || client->phase2_sent)
        return false;
    client->state = XSMP_WANTS_PHASE2;
    return true;
}

bool xsmp_save_done(struct xsmp_shutdown *shutdown, uint64_t peer, bool success)
{
    struct xsmp_client *client = client_for(shutdown, peer);
    if (!client || !client->save_pending)
        return false;
    if (shutdown->state == XSMP_CANCEL_REQUIRED || shutdown->state == XSMP_CANCELLED) {
        // ShutdownCancelled does not carry a generation on the wire. Drain
        // the old completion before starting another save on this connection.
        client->save_pending = false;
        return true;
    }
    if (!saving_client(shutdown, peer) || client->state != XSMP_WAITING)
        return false;
    client->save_pending = false;
    if (success) {
        client->state = XSMP_PREPARED;
        check_ready(shutdown);
    } else {
        shutdown->state = XSMP_CANCEL_REQUIRED;
    }
    return true;
}

bool xsmp_finish(struct xsmp_shutdown *shutdown, uint64_t generation, bool commit)
{
    if (!generation || generation != shutdown->generation)
        return false;

    if (commit) {
        if (shutdown->state != XSMP_READY)
            return false;
        shutdown->state = XSMP_COMMITTED;
    } else if (shutdown->state == XSMP_PREPARING || shutdown->state == XSMP_READY ||
               shutdown->state == XSMP_CANCEL_REQUIRED) {
        shutdown->state = XSMP_CANCELLED;
    } else {
        return false;
    }
    return true;
}

enum xsmp_message xsmp_next(struct xsmp_shutdown *shutdown, uint64_t *peer)
{
    if (shutdown->state == XSMP_CANCELLED || shutdown->state == XSMP_COMMITTED) {
        for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
            struct xsmp_client *client = &shutdown->clients[i];
            if (client->peer && client->save_sent && client->state != XSMP_COMPLETE) {
                *peer = client->peer;
                client->state = XSMP_COMPLETE;
                return shutdown->state == XSMP_CANCELLED ? XSMP_SHUTDOWN_CANCELLED : XSMP_DIE;
            }
        }
    }
    if (shutdown->state != XSMP_PREPARING)
        return XSMP_NO_MESSAGE;

    bool has_interactor = false, phase2_ready = true;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
        struct xsmp_client *client = &shutdown->clients[i];
        if (!client->peer)
            continue;
        if (!client->save_sent) {
            client->save_sent = true;
            client->save_pending = true;
            *peer = client->peer;
            return XSMP_SAVE_YOURSELF;
        }
        has_interactor |= client->state == XSMP_INTERACTING;
        phase2_ready &= client->state == XSMP_WANTS_PHASE2 || client->state == XSMP_PREPARED ||
                        client->phase2_sent;
    }

    if (!has_interactor) {
        for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
            struct xsmp_client *client = &shutdown->clients[i];
            if (client->state == XSMP_WANTS_INTERACTION) {
                client->state = XSMP_INTERACTING;
                *peer = client->peer;
                return XSMP_INTERACT;
            }
        }
    }
    if (!has_interactor && phase2_ready) {
        for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
            struct xsmp_client *client = &shutdown->clients[i];
            if (client->state == XSMP_WANTS_PHASE2) {
                client->state = XSMP_WAITING;
                client->phase2_sent = true;
                *peer = client->peer;
                return XSMP_SAVE_PHASE2;
            }
        }
    }
    return XSMP_NO_MESSAGE;
}
