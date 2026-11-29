"""Fail-closed compatibility service for the initial Flatpak profile."""
import itertools
import re

from gi.repository import Gio, GLib

NAME = "org.freedesktop.portal.Desktop"
ROOT = "/org/freedesktop/portal/desktop"
REQUEST = "org.freedesktop.portal.Request"
INTERFACES = Gio.DBusNodeInfo.new_for_xml("""
<node>
 <interface name='org.freedesktop.portal.FileChooser'>
  <property name='version' type='u' access='read'/>
  <method name='OpenFile'><arg type='s' direction='in'/><arg type='s' direction='in'/>
   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
  <method name='SaveFile'><arg type='s' direction='in'/><arg type='s' direction='in'/>
   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
 </interface>
 <interface name='org.freedesktop.portal.OpenURI'>
  <property name='version' type='u' access='read'/>
  <method name='OpenURI'><arg type='s' direction='in'/><arg type='s' direction='in'/>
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


class Portal:
    def __init__(self):
        self.requests = {}
        self.serial = itertools.count(1)

    def register(self, bus, _name):
        for interface in INTERFACES.interfaces:
            bus.register_object(ROOT, interface, self.call, self.property, None)

    @staticmethod
    def property(_bus, _sender, _path, _interface, name):
        return GLib.Variant("u", 1) if name == "version" else None

    def finish(self, bus, path):
        sender, registration, _source = self.requests.pop(path)
        bus.emit_signal(sender, path, REQUEST, "Response", GLib.Variant("(ua{sv})", (2, {})))
        bus.unregister_object(registration)
        return GLib.SOURCE_REMOVE

    def close(self, bus, sender, path, _interface, _method, _args, invocation):
        owner, registration, source = self.requests[path]
        if owner != sender:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.AccessDenied", "Request belongs to another caller")
            return
        del self.requests[path]
        GLib.source_remove(source)
        invocation.return_value(None)
        bus.unregister_object(registration)

    def call(self, bus, sender, _path, interface, method, args, invocation):
        if interface.endswith(".Settings"):
            if method == "ReadAll":
                invocation.return_value(GLib.Variant("(a{sa{sv}})", ({},)))
            else:
                invocation.return_dbus_error("org.freedesktop.portal.Error.NotFound", "No setting is exported")
            return
        if len(self.requests) >= 32:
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
        registration = bus.register_object(path, REQUEST_INTERFACE, self.close, None, None)
        source = GLib.idle_add(self.finish, bus, path)
        self.requests[path] = (sender, registration, source)
        invocation.return_value(GLib.Variant("(o)", (path,)))


def main():
    loop = GLib.MainLoop()
    portal = Portal()
    owner = Gio.bus_own_name(
        Gio.BusType.SESSION, NAME, Gio.BusNameOwnerFlags.DO_NOT_QUEUE,
        portal.register, None, lambda *_: loop.quit(),
    )
    try:
        loop.run()
    finally:
        Gio.bus_unown_name(owner)


if __name__ == "__main__":
    main()
