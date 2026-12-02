#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <stdint.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include "shutdown_inhibit_abi.h"

#define LOGIN1 "org.freedesktop.login1"
#define MANAGER LOGIN1 ".Manager"
#define MAX_LEASES 64

struct Service {
    GMainLoop *loop;
    unsigned leases;
};

struct Lease {
    struct Service *service;
    int read_fd;
    uint64_t token;
};

static const char xml[] =
    "<node><interface name='" MANAGER "'>"
    "<method name='Inhibit'>"
    "<arg name='what' type='s' direction='in'/>"
    "<arg name='who' type='s' direction='in'/>"
    "<arg name='why' type='s' direction='in'/>"
    "<arg name='mode' type='s' direction='in'/>"
    "<arg name='fd' type='h' direction='out'/>"
    "</method></interface></node>";

static void release(uint64_t token)
{
    syscall(BROOK_SYS_SHUTDOWN_INHIBIT, BROOK_SHUTDOWN_INHIBIT_RELEASE, token);
}

static gboolean lease_closed(gint fd, GIOCondition condition, gpointer user)
{
    struct Lease *lease = user;
    (void)fd;
    (void)condition;
    release(lease->token);
    close(lease->read_fd);
    --lease->service->leases;
    g_free(lease);
    return G_SOURCE_REMOVE;
}

static void fail(GDBusMethodInvocation *invocation, const char *name, const char *message)
{
    g_dbus_method_invocation_return_dbus_error(invocation, name, message);
}

static void inhibit(GDBusConnection *bus, const char *sender, const char *path,
                    const char *interface, const char *method, GVariant *parameters,
                    GDBusMethodInvocation *invocation, gpointer user)
{
    struct Service *service = user;
    (void)path;
    (void)interface;
    (void)method;
    const char *what, *who, *why, *mode;
    g_variant_get(parameters, "(&s&s&s&s)", &what, &who, &why, &mode);
    (void)who; /* The kernel uses the authenticated peer to name the holder. */
    if (strcmp(what, "shutdown") || strcmp(mode, "block")) {
        fail(invocation, "org.freedesktop.DBus.Error.NotSupported",
             "Brook supports blocking shutdown inhibitors");
        return;
    }
    if (service->leases == MAX_LEASES) {
        fail(invocation, "org.freedesktop.DBus.Error.LimitsExceeded", "Too many active inhibitors");
        return;
    }
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) credentials = g_dbus_connection_call_sync(bus,
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetConnectionUnixProcessID", g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    if (!credentials) {
        fail(invocation, "org.freedesktop.DBus.Error.AccessDenied", "Could not resolve the caller");
        return;
    }
    guint32 pid;
    g_variant_get(credentials, "(u)", &pid);
    int ends[2];
    if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) < 0) {
        fail(invocation, "org.freedesktop.DBus.Error.Failed", g_strerror(errno));
        return;
    }
    g_autoptr(GUnixFDList) list = g_unix_fd_list_new();
    const int handle = g_unix_fd_list_append(list, ends[1], &error);
    close(ends[1]);
    if (handle < 0) {
        close(ends[0]);
        fail(invocation, "org.freedesktop.DBus.Error.Failed", error->message);
        return;
    }
    char reason[BROOK_SHUTDOWN_INHIBIT_REASON_BYTES];
    g_strlcpy(reason, why, sizeof(reason));
    const char *invalid = NULL;
    if (!g_utf8_validate(reason, -1, &invalid))
        reason[invalid - reason] = '\0';
    const long token = syscall(BROOK_SYS_SHUTDOWN_INHIBIT, BROOK_SHUTDOWN_INHIBIT_ACQUIRE,
                                (unsigned long)pid, reason);
    if (token < 0) {
        const int saved = errno;
        close(ends[0]);
        fail(invocation, "org.freedesktop.DBus.Error.Failed", g_strerror(saved));
        return;
    }
    struct Lease *lease = g_new(struct Lease, 1);
    *lease = (struct Lease){ service, ends[0], (uint64_t)token };
    ++service->leases;
    g_unix_fd_add(ends[0], G_IO_HUP | G_IO_ERR, lease_closed, lease);
    g_dbus_method_invocation_return_value_with_unix_fd_list(invocation, g_variant_new("(h)", handle), list);
}

static void lost(GDBusConnection *bus, const char *name, gpointer user)
{
    (void)bus;
    (void)name;
    g_main_loop_quit(((struct Service *)user)->loop);
}

static gboolean stop(gpointer user)
{
    g_main_loop_quit(user);
    return G_SOURCE_REMOVE;
}

int main(void)
{
    g_autoptr(GDBusConnection) bus = NULL;
    for (unsigned attempt = 0; attempt < 100 && !bus; ++attempt) {
        bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
        if (!bus)
            g_usleep(20000);
    }
    if (!bus) {
        g_printerr("brook-login1: system bus unavailable\n");
        return 1;
    }
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    struct Service service = { .loop = loop };
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(xml, NULL);
    static const GDBusInterfaceVTable methods = { .method_call = inhibit };
    if (!g_dbus_connection_register_object(bus, "/org/freedesktop/login1",
                                          node->interfaces[0], &methods, &service, NULL, NULL))
        return 1;
    g_unix_signal_add(SIGTERM, stop, loop);
    guint owner = g_bus_own_name_on_connection(bus, LOGIN1, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
                                                NULL, lost, &service, NULL);
    g_main_loop_run(loop);
    g_bus_unown_name(owner);
    return 0;
}
