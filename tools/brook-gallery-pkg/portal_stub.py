"""Fail-closed compatibility service for the initial Flatpak profile."""
import itertools
import os
import re
import sys
from dataclasses import dataclass

from shutdown_inhibit import ShutdownInhibitors

from gi.repository import Gio, GLib

NAME = "org.freedesktop.portal.Desktop"
ROOT = "/org/freedesktop/portal/desktop"
REQUEST = "org.freedesktop.portal.Request"
INHIBIT = "org.freedesktop.portal.Inhibit"
GNOME = "org.gnome.SessionManager"
GNOME_PATH = "/org/gnome/SessionManager"
DBUS = "org.freedesktop.DBus"
LOGOUT = 1
PROXY_PROOF = "brook-shutdown-peer"
MAX_REQUESTS = 32
INTERFACES = Gio.DBusNodeInfo.new_for_xml("""
<node>
 <interface name='org.freedesktop.portal.OpenURI'>
  <property name='version' type='u' access='read'/>
  <method name='OpenURI'><arg type='s' direction='in'/><arg type='s' direction='in'/>
   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
 </interface>
 <interface name='org.freedesktop.portal.Inhibit'>
  <property name='version' type='u' access='read'/>
  <method name='Inhibit'><arg type='s' direction='in'/><arg type='u' direction='in'/>
   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
 </interface>
 <interface name='org.freedesktop.portal.Settings'>
  <property name='version' type='u' access='read'/>
  <method name='ReadAll'><arg type='as' direction='in'/><arg type='a{sa{sv}}' direction='out'/></method>
  <method name='Read'><arg type='s' direction='in'/><arg type='s' direction='in'/>
   <arg type='v' direction='out'/></method>
 </interface>
</node>
""")
REQUEST_INTERFACE = Gio.DBusNodeInfo.new_for_xml("""
<node>
 <interface name='org.freedesktop.portal.Request'>
  <method name='Close'/>
  <signal name='Response'><arg type='u'/><arg type='a{sv}'/></signal>
 </interface>
</node>
""").interfaces[0]


GNOME_INTERFACE = Gio.DBusNodeInfo.new_for_xml("""
<node>
 <interface name='org.gnome.SessionManager'>
  <method name='Inhibit'><arg type='s' direction='in'/><arg type='u' direction='in'/>
   <arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='u' direction='out'/></method>
  <method name='Uninhibit'><arg type='u' direction='in'/></method>
  <method name='IsInhibited'><arg type='u' direction='in'/><arg type='b' direction='out'/></method>
 </interface>
</node>
""").interfaces[0]


@dataclass
class Request:
    sender: str
    registration: int
    source: int
    inhibition: int | None


def dbus_error(invocation, code, message):
    invocation.return_dbus_error(f"{DBUS}.Error.{code}", message)


def peer_pid(bus, sender):
    return bus.call_sync(DBUS, "/org/freedesktop/DBus", DBUS, "GetConnectionUnixProcessID",
                         GLib.Variant("(s)", (sender,)), GLib.VariantType.new("(u)"),
                         Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]


def watch_disconnects(bus, callback):
    def changed(connection, _sender, _path, _interface, _signal, args):
        name, old, new = args.unpack()
        if name.startswith(":") and old and not new:
            callback(connection, name)
    bus.signal_subscribe(DBUS, DBUS, "NameOwnerChanged", "/org/freedesktop/DBus", None,
                         Gio.DBusSignalFlags.NONE, changed)


class Portal:
    def __init__(self, inhibitors=None):
        self.requests = {}
        self.serial = itertools.count(1)
        self.inhibitors = inhibitors if inhibitors is not None else ShutdownInhibitors()

    def register(self, bus, _name):
        for interface in INTERFACES.interfaces:
            bus.register_object(ROOT, interface, self.call, self.property, None)
        watch_disconnects(bus, self.disconnected)

    @staticmethod
    def property(_bus, _sender, _path, _interface, name):
        return GLib.Variant("u", 1) if name == "version" else None

    def remove(self, bus, path):
        request = self.requests.pop(path)
        if request.source:
            GLib.source_remove(request.source)
        if request.inhibition is not None:
            self.inhibitors.release(request.inhibition)
        bus.unregister_object(request.registration)

    def disconnected(self, bus, sender):
        for path, request in list(self.requests.items()):
            if request.sender == sender:
                self.remove(bus, path)

    def finish(self, bus, path):
        request = self.requests[path]
        request.source = 0
        accepted = request.inhibition is not None
        bus.emit_signal(request.sender, path, REQUEST, "Response",
                        GLib.Variant("(ua{sv})", (0 if accepted else 2, {})))
        if not accepted:
            self.remove(bus, path)
        return GLib.SOURCE_REMOVE

    def close(self, bus, sender, path, _interface, _method, _args, invocation):
        if self.requests[path].sender != sender:
            dbus_error(invocation, "AccessDenied", "Request belongs to another caller")
            return
        self.remove(bus, path)
        invocation.return_value(None)

    def hold(self, pid, options, invocation):
        reason = options.lookup_value("reason", GLib.VariantType.new("s"))
        reason = reason.get_string() if reason else ""
        proof = options.lookup_value(PROXY_PROOF, None)
        if proof is None:
            return self.inhibitors.acquire(pid, reason)
        descriptors = invocation.get_message().get_unix_fd_list()
        if (not proof.is_of_type(GLib.VariantType.new("h")) or proof.get_handle() != 0 or
                descriptors is None or descriptors.get_length() != 1):
            raise PermissionError("Invalid shutdown peer proof")
        fd = descriptors.get(0)
        try:
            return self.inhibitors.acquire_proxied(pid, fd, reason)
        finally:
            os.close(fd)

    def call(self, bus, sender, _path, interface, method, args, invocation):
        if interface.endswith(".Settings"):
            if method == "ReadAll":
                invocation.return_value(GLib.Variant("(a{sa{sv}})", ({},)))
            else:
                invocation.return_dbus_error("org.freedesktop.portal.Error.NotFound", "No setting is exported")
            return
        if len(self.requests) >= MAX_REQUESTS:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.LimitsExceeded", "Too many pending requests")
            return
        token = args.get_child_value(2).lookup_value("handle_token", GLib.VariantType.new("s"))
        token = token.get_string() if token is not None else f"brook{next(self.serial)}"
        if not re.fullmatch(r"[a-zA-Z0-9_]{1,128}", token):
            invocation.return_dbus_error("org.freedesktop.DBus.Error.InvalidArgs", "Invalid request token")
            return
        caller = sender[1:].replace(".", "_")
        path = f"{ROOT}/request/{caller}/{token}"
        if path in self.requests:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.InvalidArgs", "Request token already in use")
            return
        inhibition = None
        if interface == INHIBIT:
            if args.get_child_value(1).get_uint32() != LOGOUT:
                dbus_error(invocation, "NotSupported", "Brook supports Logout inhibition")
                return
            try:
                pid = peer_pid(bus, sender)
                inhibition = self.hold(pid, args.get_child_value(2), invocation)
            except GLib.Error:
                dbus_error(invocation, "AccessDenied", "Could not resolve the caller")
                return
            except PermissionError:
                dbus_error(invocation, "AccessDenied", "Could not verify the shutdown caller")
                return
            except OSError as error:
                dbus_error(invocation, "Failed", f"Could not inhibit logout: {error.strerror}")
                return
        registration = bus.register_object(path, REQUEST_INTERFACE, self.close, None, None)
        if not registration:
            if inhibition is not None:
                self.inhibitors.release(inhibition)
            dbus_error(invocation, "Failed", "Could not register the request")
            return
        source = GLib.idle_add(self.finish, bus, path)
        self.requests[path] = Request(sender, registration, source, inhibition)
        invocation.return_value(GLib.Variant("(o)", (path,)))


class SessionManager:
    def __init__(self, inhibitors=None):
        self.holds = {}
        self.serial = itertools.count(1)
        self.inhibitors = inhibitors if inhibitors is not None else ShutdownInhibitors()

    def register(self, bus, _name):
        bus.register_object(GNOME_PATH, GNOME_INTERFACE, self.call, None, None)
        watch_disconnects(bus, self.disconnected)

    def disconnected(self, _bus, sender):
        for cookie, owner in list(self.holds.items()):
            if owner[0] == sender:
                self.release(cookie)

    def release(self, cookie):
        _sender, token = self.holds.pop(cookie)
        self.inhibitors.release(token)

    def call(self, bus, sender, _path, _interface, method, args, invocation):
        if method == "IsInhibited":
            invocation.return_value(GLib.Variant("(b)", (bool(self.holds) and bool(args.unpack()[0] & LOGOUT),)))
            return
        if method == "Uninhibit":
            cookie = args.unpack()[0]
            owner = self.holds.get(cookie)
            if owner is None:
                dbus_error(invocation, "InvalidArgs", "Unknown inhibition cookie")
                return
            if owner[0] != sender:
                dbus_error(invocation, "AccessDenied", "Inhibition belongs to another caller")
                return
            self.release(cookie)
            invocation.return_value(None)
            return
        _app, _window, reason, flags = args.unpack()
        if flags != LOGOUT:
            dbus_error(invocation, "NotSupported", "Brook supports Logout inhibition")
        elif len(self.holds) >= MAX_REQUESTS:
            dbus_error(invocation, "LimitsExceeded", "Too many active inhibitors")
        else:
            try:
                token = self.inhibitors.acquire(peer_pid(bus, sender), reason)
            except GLib.Error:
                dbus_error(invocation, "AccessDenied", "Could not resolve the caller")
                return
            except OSError as error:
                dbus_error(invocation, "Failed", f"Could not inhibit logout: {error.strerror}")
                return
            cookie = next(self.serial)
            self.holds[cookie] = (sender, token)
            invocation.return_value(GLib.Variant("(u)", (cookie,)))


def main(session_manager=False):
    loop = GLib.MainLoop()
    service = SessionManager() if session_manager else Portal()
    name = GNOME if session_manager else NAME
    owner = Gio.bus_own_name(
        Gio.BusType.SESSION, name, Gio.BusNameOwnerFlags.DO_NOT_QUEUE,
        service.register, None, lambda *_: loop.quit(),
    )
    try:
        loop.run()
    finally:
        Gio.bus_unown_name(owner)


if __name__ == "__main__":
    main(sys.argv[1:] == ["--session-manager"])
