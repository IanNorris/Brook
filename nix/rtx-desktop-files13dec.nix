# Files/session refresh over the seq24 features-live profile (the RTX's active profile):
# - Files (nautilus) with "New Text File…" (nix/patches/nautilus-new-text-file.patch) and the
#   brook-media-umount shim ahead of util-linux on Files' PATH (eject of /media volumes);
#   bin/{nautilus,brook-nautilus}, the desktop entry, both D-Bus services and the icons are
#   repointed at the tree's brook-nautilus-integration;
# - mimeapps.list gains text/plain=org.xfce.mousepad.desktop (the existing sections are kept);
# - brook-run (libexec/brook-run-session) and hardware-dbus source the tree's
#   brook-session-env.sh, which moves launches that start in /, /boot or /BOOT to HOME.
#   The hardware-* app wrappers all exec /nix/profile/bin/brook-run, so they need no change.
#   nix-build nix/rtx-desktop-files13dec.nix
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base ? "/nix/store/s33ch3gyyg2mal4zvdx1vvdzrx7lbpdg-brook-rtx-seq24-features-live-profile"
, oldFiles ? "/nix/store/w7pmr63xn6qman6qbs6xm9diy4p9j7g3-brook-nautilus-integration"
, name ? "brook-rtx-files13dec-profile" }:
let
  baseProfile = builtins.storePath base;
  files = import ./desktop-files.nix { inherit pkgs; };
  sessionEnv = ../data/nix-wrappers/brook-session-env.sh;
in
pkgs.runCommand name { nativeBuildInputs = [ pkgs.python3 ]; } ''
  mkdir -p "$out"
  cp -a ${baseProfile}/. "$out/"
  chmod -R u+w "$out"
  new=${files.integration}

  # Files: every profile link into the old integration moves to the same path in the new one.
  count=0
  while IFS= read -r -d "" link; do
    target=$(readlink "$link")
    ln -sfn "$new''${target#${oldFiles}}" "$link"
    test -e "$link"
    count=$((count + 1))
  done < <(find "$out" -type l -lname '${oldFiles}/*' -print0)
  test "$count" -eq 7
  test "$(readlink "$out/bin/brook-nautilus")" = "$new/bin/brook-nautilus"
  test "$(readlink "$out/share/dbus-1/services/org.gnome.Nautilus.service")" = \
       "$new/share/dbus-1/services/org.gnome.Nautilus.service"
  ! find "$out" -lname '${oldFiles}*' | grep -q .

  # Session environment: the two profile scripts that source a session-env copy.
  for script in libexec/brook-run-session bin/hardware-dbus; do
    test -f "$out/$script" && test ! -L "$out/$script"
    old=$(grep -o '/nix/store/[a-z0-9]*-brook-session-env.sh' "$out/$script")
    test "$(printf '%s\n' "$old" | wc -l)" -eq 1
    sed -i "s|$old|${sessionEnv}|" "$out/$script"
    grep -qF 'source ${sessionEnv} /tmp' "$out/$script"
  done

  # text/plain opens in Mousepad; nothing else in mimeapps.list changes.
  mime="$out/etc/xdg/mimeapps.list"
  test ! -L "$mime"
  ! grep -q '^text/plain=' "$mime"
  awk '{ print } /^\[Default Applications\]$/ { print "text/plain=org.xfce.mousepad.desktop;" }' \
    "$mime" > "$mime.new"
  mv "$mime.new" "$mime"
  test "$(grep -c '^text/plain=org.xfce.mousepad.desktop;$' "$mime")" -eq 1

  # Profile manifest: the Files package row names the new integration.
  python3 - "$out/share/brook/profile.json" "${oldFiles}" "$new" <<'PY'
  import json, sys
  from pathlib import Path
  path, old, new = Path(sys.argv[1]), Path(sys.argv[2]).name, Path(sys.argv[3]).name
  manifest = json.loads(path.read_text())
  rows = [row for field in ("packages", "extraPackages") for row in manifest[field] if row["store"] == old]
  if len(rows) != 1:
      raise SystemExit(f"expected one Files row, found {rows}")
  rows[0]["store"] = new
  path.unlink()
  path.write_text(json.dumps(manifest, separators=(",", ":"), sort_keys=True) + "\n")
  PY
''
