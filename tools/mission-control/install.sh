#!/usr/bin/env bash
# Install (or re-point) the Brook Mission Control user service at this
# checkout, then (re)start it. Re-run after moving the checkout.
set -euo pipefail
dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
unit_dir="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
mkdir -p "$unit_dir"
sed "s|@MC_DIR@|$dir|g" "$dir/brook-mission-control.service" > "$unit_dir/brook-mission-control.service"
systemctl --user daemon-reload
systemctl --user enable brook-mission-control.service
systemctl --user restart brook-mission-control.service
sleep 1
systemctl --user --no-pager --lines=5 status brook-mission-control.service
