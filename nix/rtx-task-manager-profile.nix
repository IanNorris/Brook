# Refresh Task Manager when an RTX build reuses an installed profile.
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }, base }:
let
  baseProfile = builtins.storePath base;
  taskManager = import ../tools/brook-task-manager-pkg { inherit pkgs; };
in
pkgs.runCommand "brook-rtx-task-manager-profile" { nativeBuildInputs = [ pkgs.python3 ]; } ''
  mkdir -p "$out"
  cp -a ${baseProfile}/. "$out/"
  for dir in bin share/applications share/brook; do
    test -d "$out/$dir"
    test ! -L "$out/$dir"
    chmod u+w "$out/$dir"
  done
  ln -sfn ${taskManager}/bin/brook-task-manager "$out/bin/brook-task-manager"
  ln -sfn ${taskManager}/share/applications/org.brook.TaskManager.desktop \
    "$out/share/applications/org.brook.TaskManager.desktop"
  python3 - "$out/share/brook/profile.json" "${taskManager}" "${taskManager.version}" <<'PY'
import json
from pathlib import Path
import sys

path, package = map(Path, sys.argv[1:3])
manifest = json.loads(path.read_text())
matches = [row for row in manifest["packages"] if row["name"] == "brook-task-manager"]
if len(matches) != 1:
    raise SystemExit("Expected exactly one Task Manager package in the base profile")
matches[0].update(store=package.name, version=sys.argv[3])
path.unlink()
path.write_text(json.dumps(manifest, separators=(",", ":"), sort_keys=True) + "\n")
PY
''
