# Started once by Brook init with uid 0, separate from the desktop session bus.
set -eu
export PATH=/nix/profile/bin:/nix/bin:/boot/BIN
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket
mkdir -p -m 0755 /run/dbus
/nix/profile/bin/brook-dbus --config-file=/nix/profile/bin/brook-login1-bus.conf --nofork --nosyslog &
bus=$!
trap 'kill "$bus" 2>/dev/null || :' EXIT
/nix/profile/bin/brook-login1
