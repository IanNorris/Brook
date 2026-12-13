# Brook's Files integration builds the pinned upstream application with a
# small Brook patch set. Keep its desktop ID and About metadata upstream.
#   nautilus-new-text-file.patch: "New Text File…" in the background and
#   current-folder menus; creates the file with O_EXCL and opens it in the
#   default text/plain editor.
#   files/brook-media-umount.c: the umount Files' eject button runs.
{ pkgs ? import ./nixpkgs.nix {}
, nautilus ? pkgs.nautilus.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ [ ./patches/nautilus-new-text-file.patch ];
  })
}:
let
  # Local mounts use GIO's Unix monitor. Trash needs GVfs but neither feature
  # needs a host udisks, udev or systemd session.
  gvfs = pkgs.gvfs.override { udevSupport = false; };
  # Eject/unmount from Files: GIO runs "umount <path>". This one asks the
  # kernel first (the desktop user may unmount automounted /media volumes)
  # and passes everything else to util-linux. On Files' PATH only.
  mediaUmount = pkgs.runCommandCC "brook-media-umount" { } ''
    mkdir -p "$out/bin"
    $CC -O2 -Wall -Wextra -Werror \
      -DREAL_UMOUNT='"${pkgs.lib.getBin pkgs.util-linuxMinimal}/bin/umount"' \
      -o "$out/bin/umount" ${./files/brook-media-umount.c}
  '';
in {
  inherit nautilus gvfs;
  integration = pkgs.runCommand "brook-nautilus-integration" {
    meta.license = nautilus.meta.license;
  } ''
    mkdir -p "$out/bin" "$out/etc/xdg" "$out/share/applications" "$out/share/dbus-1/services"
    cat > "$out/bin/brook-nautilus" <<'WRAPPER'
    #!${pkgs.bash}/bin/bash
    export GIO_USE_VFS=gvfs
    export GIO_EXTRA_MODULES="${gvfs}/lib/gio/modules''${GIO_EXTRA_MODULES:+:$GIO_EXTRA_MODULES}"
    export GSETTINGS_BACKEND=keyfile
    # brook-run sets the session PATH; put the media umount in front of it.
    exec /nix/profile/bin/brook-run ${pkgs.bash}/bin/bash -c 'export PATH="$0:$PATH"; exec "$@"' \
      ${mediaUmount}/bin ${nautilus}/bin/nautilus "$@"
    WRAPPER
    chmod +x "$out/bin/brook-nautilus"
    ln -s brook-nautilus "$out/bin/nautilus"
    ln -s "${nautilus}/share/icons" "$out/share/icons"

    desktop="$out/share/applications/org.gnome.Nautilus.desktop"
    cp "${nautilus}/share/applications/org.gnome.Nautilus.desktop" "$desktop"
    chmod u+w "$desktop"
    sed -i -e 's|^Exec=.*nautilus|Exec=/nix/profile/bin/brook-nautilus|' \
           -e 's|^TryExec=.*|TryExec=/nix/profile/bin/brook-nautilus|' \
           -e 's|^DBusActivatable=.*|DBusActivatable=false|' "$desktop"
    grep -qx 'Name=Files' "$desktop"
    grep -qx 'Exec=/nix/profile/bin/brook-nautilus --new-window %U' "$desktop"

    cat > "$out/etc/xdg/mimeapps.list" <<'MIME'
    [Default Applications]
    inode/directory=org.gnome.Nautilus.desktop;
    text/plain=org.xfce.mousepad.desktop;
    image/png=org.brook.Photos.desktop;
    image/jpeg=org.brook.Photos.desktop;
    image/webp=org.brook.Photos.desktop;
    image/gif=org.brook.Photos.desktop;
    image/bmp=org.brook.Photos.desktop;
    image/tiff=org.brook.Photos.desktop;
    MIME
    for name in org.gnome.Nautilus org.freedesktop.FileManager1; do
      cat > "$out/share/dbus-1/services/$name.service" <<SERVICE
    [D-BUS Service]
    Name=$name
    Exec=/nix/profile/bin/brook-nautilus --gapplication-service
    SERVICE
    done
  '';
}
