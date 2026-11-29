import unittest
from gi.repository import Gio, GLib

from portal_stub import NAME, ROOT, REQUEST


class PortalStubTest(unittest.TestCase):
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
        try:
            for method, interface in (("OpenFile", "FileChooser"), ("SaveFile", "FileChooser"),
                                      ("OpenURI", "OpenURI")):
                token = f"example{method}"
                expected = f"{ROOT}/request/{caller}/{token}"
                response = bus.call_sync(
                    NAME, ROOT, f"org.freedesktop.portal.{interface}", method,
                    GLib.Variant("(ssa{sv})", ("", "https://example.invalid",
                                               {"handle_token": GLib.Variant("s", token)})),
                    GLib.VariantType.new("(o)"), Gio.DBusCallFlags.NONE, 3000, None,
                )
                self.assertEqual(response.unpack(), (expected,))
                def timeout():
                    loop.quit()
                    return GLib.SOURCE_CONTINUE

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
