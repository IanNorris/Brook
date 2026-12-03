import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from gi.repository import Gio, GLib

from portal_stub import NAME, ROOT, REQUEST, INHIBIT, GNOME, GNOME_PATH, Portal, SessionManager


class PortalStubTest(unittest.TestCase):
    def test_file_chooser_is_unavailable(self):
        # A positive version selects the portal path in Qt, even if the
        # service rejects every OpenFile request. Let Qt choose its own dialog.
        bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        with self.assertRaises(GLib.Error) as caught:
            bus.call_sync(
                NAME, ROOT, "org.freedesktop.DBus.Properties", "Get",
                GLib.Variant("(ss)", ("org.freedesktop.portal.FileChooser", "version")),
                GLib.VariantType.new("(v)"), Gio.DBusCallFlags.NONE, 3000, None,
            )
        self.assertIn(Gio.DBusError.get_remote_error(caught.exception), (
            "org.freedesktop.DBus.Error.InvalidArgs",
            "org.freedesktop.DBus.Error.UnknownInterface",
        ))

    def test_activation_and_denied_requests(self):
        bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        responses = {}
        loop = GLib.MainLoop()

        def received(_bus, _sender, path, _interface, _signal, body):
            responses[path] = body.unpack()
            loop.quit()

        subscription = bus.signal_subscribe(NAME, REQUEST, "Response", None, None,
                                            Gio.DBusSignalFlags.NONE, received)
        caller = bus.get_unique_name()[1:].replace(".", "_")
        expected = f"{ROOT}/request/{caller}/exampleOpenURI"

        def timeout():
            loop.quit()
            return GLib.SOURCE_CONTINUE

        try:
            response = bus.call_sync(
                NAME, ROOT, "org.freedesktop.portal.OpenURI", "OpenURI",
                GLib.Variant("(ssa{sv})", ("", "https://example.invalid",
                                           {"handle_token": GLib.Variant("s", "exampleOpenURI")})),
                GLib.VariantType.new("(o)"), Gio.DBusCallFlags.NONE, 3000, None,
            )
            self.assertEqual(response.unpack(), (expected,))
            source = GLib.timeout_add(3000, timeout)
            try:
                loop.run()
            finally:
                GLib.source_remove(source)
            self.assertEqual(responses.pop(expected, None), (2, {}))
        finally:
            bus.signal_unsubscribe(subscription)


class FakeInhibitors:
    def __init__(self, evidence):
        self.evidence = Path(evidence)
        self.cookie = 0

    def line(self, message):
        with self.evidence.open("a") as out:
            out.write(message + "\n")

    def acquire(self, pid, reason):
        self.cookie += 1
        self.line(f"acquire {pid} {reason}")
        return self.cookie

    def acquire_proxied(self, pid, fd, reason):
        if os.read(fd, 12) != b"fixture-peer":
            raise PermissionError("fixture proof rejected")
        self.cookie += 1
        self.line(f"proxied {pid} {reason}")
        return self.cookie

    def release(self, cookie):
        self.line(f"release {cookie}")


def run_inhibit_fixture(kind, name, evidence):
    loop = GLib.MainLoop()
    service = (Portal if kind == "portal" else SessionManager)(FakeInhibitors(evidence))
    owner = Gio.bus_own_name(Gio.BusType.SESSION, name, Gio.BusNameOwnerFlags.DO_NOT_QUEUE,
                             service.register, None, lambda *_: loop.quit())
    try:
        loop.run()
    finally:
        Gio.bus_unown_name(owner)


class InhibitAdapterTest(unittest.TestCase):
    def start_fixture(self, kind):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.evidence = Path(tmp.name) / "requests"
        self.destination = f"org.brook.Test.Shutdown{kind.title()}"
        fixture = subprocess.Popen([sys.executable, "-c",
                                    "from test_portal_stub import run_inhibit_fixture; "
                                    "import sys; run_inhibit_fixture(*sys.argv[1:])",
                                    kind, self.destination, str(self.evidence)])
        self.addCleanup(fixture.wait, 5)
        self.addCleanup(fixture.terminate)
        self.bus = self.new_connection()
        other = self.new_connection()
        self.addCleanup(other.close_sync, None)
        self.addCleanup(self.bus.close_sync, None)
        deadline = time.monotonic() + 5
        while not self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus", "NameHasOwner",
                                     GLib.Variant("(s)", (self.destination,)),
                                     GLib.VariantType.new("(b)"), Gio.DBusCallFlags.NONE,
                                     3000, None).unpack()[0]:
            self.assertLess(time.monotonic(), deadline)
            self.assertIsNone(fixture.poll())
            time.sleep(.01)
        return other

    @staticmethod
    def new_connection():
        return Gio.DBusConnection.new_for_address_sync(
            os.environ["DBUS_SESSION_BUS_ADDRESS"],
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)

    def call(self, bus, path, iface, method, args, result):
        return bus.call_sync(self.destination, path, iface, method, args,
                             GLib.VariantType.new(result), Gio.DBusCallFlags.NONE, 3000, None).unpack()

    def wait_evidence(self, expected):
        deadline = time.monotonic() + 5
        while True:
            if self.evidence.exists() and self.evidence.read_text().splitlines() == expected:
                return
            self.assertLess(time.monotonic(), deadline, self.evidence.read_text() if self.evidence.exists() else "")
            time.sleep(.01)

    def test_portal_request_close_and_disconnect(self):
        other = self.start_fixture("portal")
        options = {"reason": GLib.Variant("s", "Saving a document")}
        args = GLib.Variant("(sua{sv})", ("", 1, options))
        handle, = self.call(self.bus, ROOT, INHIBIT, "Inhibit", args, "(o)")
        with self.assertRaises(GLib.Error) as caught:
            self.call(other, handle, REQUEST, "Close", None, "()")
        self.assertEqual(Gio.DBusError.get_remote_error(caught.exception), "org.freedesktop.DBus.Error.AccessDenied")
        self.call(self.bus, handle, REQUEST, "Close", None, "()")
        transient = self.new_connection()
        try:
            self.call(transient, ROOT, INHIBIT, "Inhibit", args, "(o)")
        finally:
            transient.close_sync(None)
        self.wait_evidence([f"acquire {os.getpid()} Saving a document", "release 1",
                            f"acquire {os.getpid()} Saving a document", "release 2"])

    def test_portal_proof_rejection_and_disconnect(self):
        self.start_fixture("portal")
        transient = self.new_connection()
        typed = {"reason": GLib.Variant("s", "Proxied save"),
                 "brook-shutdown-peer": GLib.Variant("h", 0)}
        args = GLib.Variant("(sua{sv})", ("", 1, typed))
        try:
            with self.assertRaises(GLib.Error) as missing:
                self.call(transient, ROOT, INHIBIT, "Inhibit", args, "(o)")
            self.assertEqual(Gio.DBusError.get_remote_error(missing.exception),
                             "org.freedesktop.DBus.Error.AccessDenied")
            wrong = {**typed, "brook-shutdown-peer": GLib.Variant("s", "0")}
            with self.assertRaises(GLib.Error) as malformed:
                self.call(transient, ROOT, INHIBIT, "Inhibit", GLib.Variant("(sua{sv})", ("", 1, wrong)), "(o)")
            self.assertEqual(Gio.DBusError.get_remote_error(malformed.exception),
                             "org.freedesktop.DBus.Error.AccessDenied")

            def request(payload):
                read, write = os.pipe()
                try:
                    os.write(write, payload)
                finally:
                    os.close(write)
                fds = Gio.UnixFDList.new()
                try:
                    fds.append(read)
                finally:
                    os.close(read)
                return transient.call_with_unix_fd_list_sync(
                    self.destination, ROOT, INHIBIT, "Inhibit", args, GLib.VariantType.new("(o)"),
                    Gio.DBusCallFlags.NONE, 3000, fds, None)

            with self.assertRaises(GLib.Error) as forged:
                request(b"forged-proof")
            self.assertEqual(Gio.DBusError.get_remote_error(forged.exception),
                             "org.freedesktop.DBus.Error.AccessDenied")
            self.assertFalse(self.evidence.exists())
            reply, _ = request(b"fixture-peer")
            self.assertTrue(reply.unpack()[0].startswith(ROOT + "/request/"))
        finally:
            transient.close_sync(None)
        self.wait_evidence([f"proxied {os.getpid()} Proxied save", "release 1"])

    def test_gnome_cookie_owner_and_disconnect(self):
        other = self.start_fixture("gnome")
        args = GLib.Variant("(susu)", ("editor", 0, "Unsaved file", 1))
        cookie, = self.call(self.bus, GNOME_PATH, GNOME, "Inhibit", args, "(u)")
        one = GLib.Variant("(u)", (1,))
        self.assertEqual(self.call(self.bus, GNOME_PATH, GNOME, "IsInhibited", one, "(b)"), (True,))
        saved = GLib.Variant("(u)", (cookie,))
        with self.assertRaises(GLib.Error) as caught:
            self.call(other, GNOME_PATH, GNOME, "Uninhibit", saved, "()")
        self.assertEqual(Gio.DBusError.get_remote_error(caught.exception), "org.freedesktop.DBus.Error.AccessDenied")
        self.call(self.bus, GNOME_PATH, GNOME, "Uninhibit", saved, "()")
        self.assertEqual(self.call(self.bus, GNOME_PATH, GNOME, "IsInhibited", one, "(b)"), (False,))
        transient = self.new_connection()
        try:
            self.call(transient, GNOME_PATH, GNOME, "Inhibit", args, "(u)")
        finally:
            transient.close_sync(None)
        self.wait_evidence([f"acquire {os.getpid()} Unsaved file", "release 1",
                            f"acquire {os.getpid()} Unsaved file", "release 2"])


if __name__ == "__main__":
    unittest.main()
