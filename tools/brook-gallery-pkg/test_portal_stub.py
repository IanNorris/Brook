import unittest
from gi.repository import Gio, GLib

from portal_stub import NAME, ROOT, REQUEST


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


if __name__ == "__main__":
    unittest.main()
