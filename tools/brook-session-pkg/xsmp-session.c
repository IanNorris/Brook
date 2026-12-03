#define _GNU_SOURCE
#include "xsmp-session.h"
#include "shutdown_inhibit_abi.h"

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static long brook_xsmp(unsigned operation, unsigned long value, const char *id)
{
    return syscall(BROOK_SYS_SHUTDOWN_INHIBIT, (long)operation, value, id, 0L, 0L, 0L);
}

static Bool same_uid_already_checked(char *host)
{
    (void)host;
    // The ICE host string is client data. Only xsmp_session_accept admits
    // sockets for the manager, based on the kernel's local credentials.
    return True;
}

static Status register_client(SmsConn sm, SmPointer context, char *previous)
{
    struct xsmp_connection *connection = context;
    // Session restore is separate from saving on shutdown.
    if (previous) {
        free(previous);
        return 0;
    }
    char *id = SmsGenerateClientID(sm);
    if (!id)
        return 0;
    const Status accepted = SmsRegisterClientReply(sm, id);
    free(id);
    if (!accepted)
        return 0;
    connection->registered = true;
    connection->initializing = true;
    SmsSaveYourself(sm, SmSaveLocal, False, SmInteractStyleNone, False);
    return 1;
}

static void interact_request(SmsConn sm, SmPointer context, int dialog)
{
    (void)sm;
    (void)dialog;
    struct xsmp_connection *connection = context;
    xsmp_interact_request(&connection->owner->shutdown, connection->peer);
}

static void interact_done(SmsConn sm, SmPointer context, Bool cancel)
{
    (void)sm;
    struct xsmp_connection *connection = context;
    xsmp_interact_done(&connection->owner->shutdown, connection->peer, cancel);
}

static void save_request(SmsConn sm, SmPointer context, int type, Bool shutdown,
                         int interaction, Bool fast, Bool global)
{
    (void)sm;
    (void)context;
    (void)type;
    (void)shutdown;
    (void)interaction;
    (void)fast;
    (void)global;
    // Client requests may never start a machine power transition.
}

static void phase2_request(SmsConn sm, SmPointer context)
{
    struct xsmp_connection *connection = context;
    if (connection->initializing) {
        SmsSaveYourselfPhase2(sm);
        return;
    }
    xsmp_phase2_request(&connection->owner->shutdown, connection->peer);
}

static void save_done(SmsConn sm, SmPointer context, Bool success)
{
    struct xsmp_connection *connection = context;
    if (connection->initializing) {
        connection->initializing = false;
        if (connection->owner->brook_enabled) {
            const long token = brook_xsmp(BROOK_SHUTDOWN_XSMP_REGISTER,
                                         (unsigned long)IceConnectionNumber(connection->ice), NULL);
            if (token > 0)
                connection->brook_token = (uint64_t)token;
        }
        SmsSaveComplete(sm);
        return;
    }
    xsmp_save_done(&connection->owner->shutdown, connection->peer, success);
}

static void close_request(SmsConn sm, SmPointer context, int count, char **reasons)
{
    (void)sm;
    struct xsmp_connection *connection = context;
    connection->closed = true;
    SmFreeReasons(count, reasons);
}

static void set_properties(SmsConn sm, SmPointer context, int count, SmProp **properties)
{
    (void)sm;
    (void)context;
    // Properties (including the advertised process ID) are not credentials.
    for (int i = 0; i < count; ++i)
        SmFreeProperty(properties[i]);
    free(properties);
}

static void delete_properties(SmsConn sm, SmPointer context, int count, char **names)
{
    (void)sm;
    (void)context;
    SmFreeReasons(count, names);
}

static void get_properties(SmsConn sm, SmPointer context)
{
    (void)context;
    SmsReturnProperties(sm, 0, NULL);
}

static Status new_client(SmsConn sm, SmPointer context, unsigned long *mask,
                         SmsCallbacks *callbacks, char **failure)
{
    struct xsmp_session *session = context;
    IceConn ice = SmsGetIceConnection(sm);
    struct xsmp_connection *connection = NULL;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i)
        if (session->connection[i].ice == ice) {
            connection = &session->connection[i];
            break;
        }
    if (!connection || connection->sm || connection->closed) {
        *failure = strdup("Unverified local XSMP connection");
        return 0;
    }
    connection->sm = sm;
    *callbacks = (SmsCallbacks){
        .register_client = {register_client, connection},
        .interact_request = {interact_request, connection},
        .interact_done = {interact_done, connection},
        .save_yourself_request = {save_request, connection},
        .save_yourself_phase2_request = {phase2_request, connection},
        .save_yourself_done = {save_done, connection},
        .close_connection = {close_request, connection},
        .set_properties = {set_properties, connection},
        .delete_properties = {delete_properties, connection},
        .get_properties = {get_properties, connection},
    };
    *mask = SmsRegisterClientProcMask | SmsInteractRequestProcMask | SmsInteractDoneProcMask |
        SmsSaveYourselfRequestProcMask | SmsSaveYourselfP2RequestProcMask |
        SmsSaveYourselfDoneProcMask | SmsCloseConnectionProcMask | SmsSetPropertiesProcMask |
        SmsDeletePropertiesProcMask | SmsGetPropertiesProcMask;
    return 1;
}

static void forget_connection(struct xsmp_connection *connection)
{
    xsmp_disconnect(&connection->owner->shutdown, connection->peer);
    if (connection->brook_token)
        brook_xsmp(BROOK_SHUTDOWN_XSMP_UNREGISTER, (unsigned long)connection->brook_token, NULL);
    SmsConn sm = connection->sm;
    *connection = (struct xsmp_connection){0};
    if (sm)
        SmsCleanUp(sm);
}

static void watch_connection(IceConn ice, IcePointer context, Bool opening, IcePointer *data)
{
    (void)data;
    struct xsmp_session *session = context;
    if (opening)
        return;
    // ICE invokes its close watchers before freeing its connection. Drop
    // libSM's registration while its ICE handle is still valid.
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i)
        if (session->connection[i].ice == ice) {
            forget_connection(&session->connection[i]);
            return;
        }
}

static void io_error(IceConn ice)
{
    (void)ice;
    // IceProcessMessages reports I/O failure to the owning loop.
}

bool xsmp_session_initialize(struct xsmp_session *session, uid_t uid, char *error, int error_size)
{
    *session = (struct xsmp_session){.uid = uid};
    if (!IceAddConnectionWatch(watch_connection, session))
        return false;
    if (!SmsInitialize("Brook", "1", new_client, session, same_uid_already_checked,
                       error_size, error)) {
        IceRemoveConnectionWatch(watch_connection, session);
        return false;
    }
    session->previous_io_error = IceSetIOErrorHandler(io_error);
    return true;
}

void xsmp_session_destroy(struct xsmp_session *session)
{
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i)
        xsmp_session_close(&session->connection[i]);
    IceRemoveConnectionWatch(watch_connection, session);
    IceSetIOErrorHandler(session->previous_io_error);
}

bool xsmp_session_accept(struct xsmp_session *session, IceListenObj listener)
{
    const int listening_fd = IceGetListenConnectionNumber(listener);
    struct sockaddr_storage address;
    socklen_t size = sizeof(address);
    if (getsockname(listening_fd, (struct sockaddr *)&address, &size) ||
        address.ss_family != AF_UNIX)
        return false;

    struct xsmp_connection *connection = NULL;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i)
        if (!session->connection[i].ice) {
            connection = &session->connection[i];
            break;
        }

    IceAcceptStatus status;
    IceConn ice = IceAcceptConnection(listener, &status);
    if (!ice)
        return false;
    IceSetShutdownNegotiation(ice, False);
    struct ucred identity;
    size = sizeof(identity);
    if (!connection ||
        getsockopt(IceConnectionNumber(ice), SOL_SOCKET, SO_PEERCRED, &identity, &size) ||
        size != sizeof(identity) || identity.uid != session->uid || identity.pid <= 0) {
        IceCloseConnection(ice);
        return false;
    }

    *connection = (struct xsmp_connection){
        .owner = session, .ice = ice, .pid = identity.pid, .peer = ++session->last_peer,
    };
    IceSetHostBasedAuthProc(listener, same_uid_already_checked);
    return true;
}

void xsmp_session_close(struct xsmp_connection *connection)
{
    if (!connection->ice)
        return;
    IceConn ice = connection->ice;
    forget_connection(connection);
    IceCloseConnection(ice);
}

bool xsmp_session_process(struct xsmp_connection *connection)
{
    if (!connection->ice)
        return false;
    const IceProcessMessagesStatus status = IceProcessMessages(connection->ice, NULL, NULL);
    if (!connection->ice)
        return false;
    if (status == IceProcessMessagesSuccess && !connection->closed)
        return true;
    xsmp_session_close(connection);
    return false;
}

bool xsmp_session_begin(struct xsmp_session *session, uint64_t generation)
{
    uint64_t peers[XSMP_CLIENT_LIMIT];
    unsigned count = 0;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
        const struct xsmp_connection *connection = &session->connection[i];
        if (connection->registered && !connection->closed && !connection->initializing &&
            (!session->brook_enabled || connection->brook_token))
            peers[count++] = connection->peer;
    }
    return xsmp_begin(&session->shutdown, generation, peers, count);
}

void xsmp_session_dispatch(struct xsmp_session *session)
{
    uint64_t peer;
    enum xsmp_message event;
    while ((event = xsmp_next(&session->shutdown, &peer)) != XSMP_NO_MESSAGE) {
        for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
            struct xsmp_connection *connection = &session->connection[i];
            if (connection->peer != peer || !connection->sm || connection->closed)
                continue;
            switch (event) {
            case XSMP_SAVE_YOURSELF:
                SmsSaveYourself(connection->sm, SmSaveBoth, True, SmInteractStyleAny, False);
                break;
            case XSMP_INTERACT: SmsInteract(connection->sm); break;
            case XSMP_SAVE_PHASE2: SmsSaveYourselfPhase2(connection->sm); break;
            case XSMP_DIE: SmsDie(connection->sm); break;
            case XSMP_SHUTDOWN_CANCELLED: SmsShutdownCancelled(connection->sm); break;
            case XSMP_NO_MESSAGE: break;
            }
            break;
        }
    }
}

void xsmp_session_enable_brook(struct xsmp_session *session)
{
    session->brook_enabled = true;
}

static void cancel_brook_attempt(struct xsmp_session *session)
{
    if (!session->brook_attempt[0])
        return;
    xsmp_finish(&session->shutdown, session->shutdown.generation, false);
    xsmp_session_dispatch(session);
    session->brook_attempt[0] = 0;
}

bool xsmp_session_poll_brook(struct xsmp_session *session)
{
    struct brook_shutdown_xsmp_request request = {0};
    if (!session->brook_enabled)
        return false;
    if (brook_xsmp(BROOK_SHUTDOWN_XSMP_POLL, (unsigned long)&request, NULL) < 0) {
        cancel_brook_attempt(session);
        return false;
    }
    if (strcmp(session->brook_attempt, request.id) != 0)
        cancel_brook_attempt(session);
    if (request.action == BROOK_SHUTDOWN_XSMP_IDLE)
        return true;

    struct xsmp_shutdown *shutdown = &session->shutdown;
    if (!session->brook_attempt[0]) {
        if (request.action != BROOK_SHUTDOWN_XSMP_PREPARE ||
            !xsmp_session_begin(session, shutdown->generation + 1))
            return false;
        memcpy(session->brook_attempt, request.id, sizeof(request.id));
    }
    xsmp_session_dispatch(session);
    if (request.action == BROOK_SHUTDOWN_XSMP_PREPARE) {
        if (shutdown->state == XSMP_CANCEL_REQUIRED) {
            brook_xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_VETO, request.id);
            cancel_brook_attempt(session);
        } else if (shutdown->state == XSMP_READY) {
            if (brook_xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_PREPARED, request.id) < 0)
                cancel_brook_attempt(session);
        }
        return true;
    }

    if (request.action != BROOK_SHUTDOWN_XSMP_COMMIT || shutdown->state != XSMP_READY)
        return false;
    if (brook_xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT, request.id) < 0) {
        cancel_brook_attempt(session);
        return false;
    }
    xsmp_finish(shutdown, shutdown->generation, true);
    xsmp_session_dispatch(session);
    session->brook_attempt[0] = 0;
    return brook_xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_DELIVERED, request.id) == 0;
}
