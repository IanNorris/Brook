# Desktop time zone

The desktop defaults to `Etc/UTC`. Select an IANA zone when building the boot
set, for example `build_rtx_smoke_files.py --timezone Europe/London …`.
`BROOK_TIMEZONE` is the equivalent setting for builders that use
`make_initrd.sh`. The Nix shell supplies the pinned `BROOK_ZONEINFO` directory.

The initrd includes the selected TZif file and the UTC fallback under
`/usr/share/zoneinfo`. At boot, Brook exposes `/etc/localtime` as a symlink to
the selected zone and publishes its name in `/etc/timezone`. Rebuild and restart
to change the selection. Steam's launcher reproduces the link and zone name
inside its private root and passes the name to nested runtimes.

Brook keeps realtime and the RTC in UTC. The taskbar uses the same TZif
transitions, expanded at build time through 2100. Update the boot set when IANA
changes the rules for the selected region.
