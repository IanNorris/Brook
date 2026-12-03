#include <X11/SM/SMlib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct app {
    unsigned cancels;
    bool saved_initial, finished;
};

static void report(const char *event)
{
    puts(event);
    fflush(stdout);
}

static void veto(SmcConn sm, SmPointer data)
{
    (void)data;
    SmcInteractDone(sm, True);
    SmcSaveYourselfDone(sm, False);
}

static void save(SmcConn sm, SmPointer data, int type, Bool shutdown,
                 int style, Bool fast)
{
    (void)type;
    (void)fast;
    struct app *app = data;
    if (!shutdown) {
        assert(!app->saved_initial && style == SmInteractStyleNone);
        SmcSaveYourselfDone(sm, True);
    } else {
        assert(app->saved_initial && style == SmInteractStyleAny);
        if (!app->cancels)
            assert(SmcInteractRequest(sm, SmDialogNormal, veto, app));
        else
            SmcSaveYourselfDone(sm, True);
    }
}

static void die(SmcConn sm, SmPointer data)
{
    (void)sm;
    struct app *app = data;
    assert(app->cancels == 1);
    app->finished = true;
    report("BROOK_REAL_XSMP_DIE");
}

static void save_complete(SmcConn sm, SmPointer data)
{
    (void)sm;
    struct app *app = data;
    app->saved_initial = true;
    report("BROOK_REAL_XSMP_READY");
}

static void cancelled(SmcConn sm, SmPointer data)
{
    (void)sm;
    struct app *app = data;
    assert(!app->cancels && app->saved_initial);
    ++app->cancels;
    report("BROOK_REAL_XSMP_CANCELLED");
}

int main(void)
{
    const char *address = getenv("SESSION_MANAGER");
    assert(address && strncmp(address, "unix/", 5) == 0);
    const char *path = strchr(address + 5, ':');
    assert(path && strstr(path + 1, "/brook-xsmp.sock"));
    struct app app = {0};
    SmcCallbacks callbacks = {
        .save_yourself = {save, &app},
        .die = {die, &app},
        .save_complete = {save_complete, &app},
        .shutdown_cancelled = {cancelled, &app},
    };
    char *id, error[128];
    SmcConn sm = SmcOpenConnection(NULL, NULL, 1, 0,
        SmcSaveYourselfProcMask | SmcDieProcMask | SmcSaveCompleteProcMask |
        SmcShutdownCancelledProcMask, &callbacks, NULL, &id, sizeof(error), error);
    if (!sm) {
        fprintf(stderr, "libSM fixture: %s\n", error);
        return 1;
    }
    free(id);
    while (!app.finished)
        assert(IceProcessMessages(SmcGetIceConnection(sm), NULL, NULL) == IceProcessMessagesSuccess);
    SmcCloseConnection(sm, 0, NULL);
    return 0;
}
