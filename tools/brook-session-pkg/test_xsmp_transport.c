#define _GNU_SOURCE
#include "xsmp-session.h"

#include <assert.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// libICE's transport switch is used by existing X session managers. Only
// the fixture listens; the adapter verifies AF_UNIX before accepting.
extern int _IceTransNoListen(const char *);

struct trial_client {
    bool initial, cancelled, died, abrupt;
};

static void on_interact(SmcConn sm, SmPointer context)
{
    (void)context;
    SmcInteractDone(sm, True);
    SmcSaveYourselfDone(sm, False);
}

static void on_save(SmcConn sm, SmPointer context, int type, Bool shutdown, int style, Bool fast)
{
    (void)type;
    (void)fast;
    struct trial_client *client = context;
    if (!shutdown) {
        assert(!client->initial && style == SmInteractStyleNone);
        SmcSaveYourselfDone(sm, True);
    } else if (!client->cancelled) {
        assert(client->initial && style == SmInteractStyleAny);
        assert(SmcInteractRequest(sm, SmDialogNormal, on_interact, context));
    } else {
        SmcSaveYourselfDone(sm, True);
    }
}

static void on_save_complete(SmcConn sm, SmPointer context)
{
    (void)sm;
    struct trial_client *client = context;
    if (client->abrupt)
        _exit(0);
    client->initial = true;
}

static void on_cancel(SmcConn sm, SmPointer context)
{
    (void)sm;
    struct trial_client *client = context;
    assert(client->initial && !client->cancelled);
    client->cancelled = true;
}

static void on_die(SmcConn sm, SmPointer context)
{
    (void)sm;
    struct trial_client *client = context;
    assert(client->cancelled);
    client->died = true;
}

static void run_client(char *address, bool abrupt)
{
    struct trial_client client = {.abrupt = abrupt};
    SmcCallbacks callbacks = {
        .save_yourself = {on_save, &client},
        .die = {on_die, &client},
        .save_complete = {on_save_complete, &client},
        .shutdown_cancelled = {on_cancel, &client},
    };
    char error[128], *id = NULL;
    SmcConn sm = SmcOpenConnection(address, NULL, 1, 0,
        SmcSaveYourselfProcMask | SmcDieProcMask |
        SmcSaveCompleteProcMask | SmcShutdownCancelledProcMask,
        &callbacks, NULL, &id, sizeof(error), error);
    if (!sm) {
        fprintf(stderr, "SmcOpenConnection: %s\n", error);
        exit(1);
    }
    free(id);
    // This spoofed XSMP property must not determine the host process identity.
    char spoof[] = "1";
    SmPropValue value = {.length = sizeof(spoof) - 1, .value = spoof};
    SmProp property = {.name = SmProcessID, .type = SmARRAY8, .num_vals = 1, .vals = &value};
    SmProp *properties[] = {&property};
    SmcSetProperties(sm, 1, properties);
    while (!client.died)
        assert(IceProcessMessages(SmcGetIceConnection(sm), NULL, NULL) == IceProcessMessagesSuccess);
    SmcCloseConnection(sm, 0, NULL);
    _exit(0);
}

static bool drive(struct xsmp_session *session)
{
    bool connected = false;
    for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
        struct xsmp_connection *connection = &session->connection[i];
        if (!connection->ice)
            continue;
        struct pollfd fd = {.fd = IceConnectionNumber(connection->ice), .events = POLLIN};
        if (poll(&fd, 1, 25) > 0)
            xsmp_session_process(connection);
        connected |= connection->ice != NULL;
    }
    xsmp_session_dispatch(session);
    return connected;
}

int main(void)
{
    alarm(15);
    _IceTransNoListen("tcp");
    _IceTransNoListen("inet");
    _IceTransNoListen("inet6");
    struct xsmp_session session;
    IceListenObj *listeners;
    int count;
    char error[128], name[32];
    snprintf(name, sizeof(name), "brook-test-%ld", (long)getpid());
    assert(xsmp_session_initialize(&session, getuid(), error, sizeof(error)));
    if (!IceListenForWellKnownConnections(name, &count, &listeners, sizeof(error), error)) {
        fprintf(stderr, "IceListenForWellKnownConnections: %s\n", error);
        return 1;
    }
    assert(count > 0);
    IceListenObj listener = NULL;
    for (int i = 0; i < count; ++i) {
        struct sockaddr_un address;
        socklen_t size = sizeof(address);
        assert(!getsockname(IceGetListenConnectionNumber(listeners[i]),
                            (struct sockaddr *)&address, &size));
        assert(address.sun_family == AF_UNIX);
        if (address.sun_path[0])
            listener = listeners[i];
    }
    assert(listener);
    struct sockaddr_un local;
    socklen_t size = sizeof(local);
    assert(!getsockname(IceGetListenConnectionNumber(listener), (struct sockaddr *)&local, &size));
    int wrong_uid = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(wrong_uid >= 0 && !connect(wrong_uid, (struct sockaddr *)&local, size));
    session.uid ^= 1;
    assert(!xsmp_session_accept(&session, listener));
    assert(!session.connection[0].ice);
    session.uid = getuid();
    close(wrong_uid);

    char *address = IceGetListenConnectionString(listener);
    pid_t child = fork();
    assert(child >= 0);
    if (!child)
        run_client(address, true);
    assert(xsmp_session_accept(&session, listener));
    assert(session.connection[0].pid == child);
    while (drive(&session))
        ;
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && !WEXITSTATUS(status));

    child = fork();
    assert(child >= 0);
    if (!child)
        run_client(address, false);
    free(address);
    assert(xsmp_session_accept(&session, listener));
    assert(session.connection[0].pid == child);
    while (!session.connection[0].registered || session.connection[0].initializing)
        assert(drive(&session));

    assert(xsmp_session_begin(&session, 1));
    while (session.shutdown.state == XSMP_PREPARING)
        assert(drive(&session));
    assert(session.shutdown.state == XSMP_CANCEL_REQUIRED);
    assert(!xsmp_finish(&session.shutdown, 1, true));
    assert(xsmp_finish(&session.shutdown, 1, false));
    xsmp_session_dispatch(&session);
    while (!xsmp_session_begin(&session, 2))
        assert(drive(&session));
    while (session.shutdown.state == XSMP_PREPARING)
        assert(drive(&session));
    assert(session.shutdown.state == XSMP_READY);
    assert(xsmp_finish(&session.shutdown, 2, true));
    xsmp_session_dispatch(&session);
    while (drive(&session))
        ;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
    xsmp_session_destroy(&session);
    IceFreeListenObjs(count, listeners);
    puts("XSMP ICE local peer, cancel, commit and disconnect passed");
    return 0;
}
