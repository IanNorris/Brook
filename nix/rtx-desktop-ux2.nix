# ux2 profile refresh over the sequence 19 int30e profile (the RTX's active profile):
# - Photos (org.brook.Photos, markup mode) with image/* defaults in mimeapps.list,
#   so snip's Open/Edit and a double-click in Files reach it;
# - waylandd/brook-xwm with the clipboard and X11 CLIPBOARD bridge, and brook-clip,
#   which the kernel's snip worker runs from /nix/profile/bin after each save.
# The set's /boot/bin WAYLANDD/BROOKXWM are the same build; the profile copies are for
# brook-clip and for any session that runs the profile's waylandd.
#   nix-build nix/rtx-desktop-ux2.nix
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base ? "/nix/store/4jhj22872kp6nlfjv5wip7sa6fgqw2zi-brook-rtx-desktop-xwayland-nvk"
, name ? "brook-rtx-desktop-ux2" }:
let
  baseProfile = builtins.storePath base;
  waylandd = import ../tools/waylandd-pkg {};   # the same build as the set's WAYLANDD/BROOKXWM
  photos = import ../tools/brook-photos-pkg {};
  images = [ "image/png" "image/jpeg" "image/webp" "image/gif" "image/bmp" "image/tiff" ];
  defaults = pkgs.lib.concatMapStrings (m: "${m}=org.brook.Photos.desktop;\n") images;
in
pkgs.runCommand name { } ''
  mkdir -p "$out"
  cp -a ${baseProfile}/. "$out/"
  chmod -R u+w "$out"
  for bin in waylandd brook-xwm; do
    test -L "$out/bin/$bin"
    ln -sfn ${waylandd}/bin/$bin "$out/bin/$bin"
  done
  ln -s ${waylandd}/bin/brook-clip "$out/bin/brook-clip"
  ln -s ${photos}/bin/brook-photos "$out/bin/brook-photos"
  ln -s ${photos}/share/applications/org.brook.Photos.desktop "$out/share/applications/org.brook.Photos.desktop"
  # Photos becomes the image default; the existing sections are kept.
  mime="$out/etc/xdg/mimeapps.list"
  ! grep -q '^image/' "$mime"
  awk -v add=${pkgs.lib.escapeShellArg defaults} '
    { print }
    /^\[Default Applications\]$/ { printf "%s", add }
  ' "$mime" > "$mime.new"
  mv "$mime.new" "$mime"
  grep -q '^image/png=org.brook.Photos.desktop;$' "$mime"
  # The launcher index is rebuilt on the device from share/applications.
''
