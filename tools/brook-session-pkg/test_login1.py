"""Exercise the minimal system bus and a live FD lease using the host fixture."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gi.repository import Gio, GLib

DBUS = "org.freedesktop.DBus"
LOGIN1 = "org.freedesktop.login1"


def stop(process):
    if process.poll() is None:
        process.terminate()
    process.wait(5)


def connect(address):
    return Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)


def verify(bus_daemon, service, system_config):
    with tempfile.TemporaryDirectory(prefix="brook-login1-") as tmp:
        root = Path(tmp)
        config = root / "bus.conf"
        address = f"unix:path={root}/bus"
        config.write_text(Path(system_config).read_text().replace('user="root"', f'user="{os.getuid()}"'))
        bus = subprocess.Popen([bus_daemon, f"--config-file={config}", f"--address={address}",
                                "--nofork", "--print-address=1"], stdout=subprocess.PIPE, text=True)
        try:
            line = bus.stdout.readline().strip()
            assert line.startswith(address), line
            log = root / "leases"
            daemon = subprocess.Popen([service], env=dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=address,
                                                         BROOK_LOGIN1_TEST_LOG=str(log)))
            try:
                client = connect(address)
                deadline = time.monotonic() + 5
                while not client.call_sync(DBUS, "/org/freedesktop/DBus", DBUS, "NameHasOwner",
                                           GLib.Variant("(s)", (LOGIN1,)),
                                           GLib.VariantType.new("(b)"), Gio.DBusCallFlags.NONE,
                                           2000, None).unpack()[0]:
                    assert time.monotonic() < deadline and daemon.poll() is None
                    time.sleep(.01)
                result, fd_list = client.call_with_unix_fd_list_sync(
                    LOGIN1, "/org/freedesktop/login1", LOGIN1 + ".Manager", "Inhibit",
                    GLib.Variant("(ssss)", ("shutdown", "fixture", "Saving backup", "block")),
                    GLib.VariantType.new("(h)"), Gio.DBusCallFlags.NONE, 2000, None, None)
                fd = fd_list.get(result.unpack()[0])
                del fd_list
                dup = os.dup(fd)
                os.close(fd)
                client.close_sync(None)
                try:
                    time.sleep(.05)
                    acquired = f"acquire {os.getpid()} Saving backup\n"
                    assert log.read_text() == acquired
                finally:
                    os.close(dup)
                while log.read_text() == acquired:
                    assert time.monotonic() < deadline
                    time.sleep(.01)
                assert log.read_text() == acquired + "release 1\n"
                client = connect(address)
                try:
                    client.call_sync(LOGIN1, "/org/freedesktop/login1", LOGIN1 + ".Manager",
                                     "Inhibit", GLib.Variant("(ssss)", ("sleep", "fixture", "", "delay")),
                                     None, Gio.DBusCallFlags.NONE, 2000, None)
                except GLib.Error as error:
                    assert Gio.DBusError.get_remote_error(error) == DBUS + ".Error.NotSupported"
                else:
                    raise AssertionError("unsupported inhibition accepted")
                client.close_sync(None)
            finally:
                stop(daemon)
        finally:
            stop(bus)
    print("LOGIN1_INHIBIT_PASS peer PID, FD duplication, disconnect, final close and unsupported modes")


if __name__ == "__main__":
    verify(*sys.argv[1:])
