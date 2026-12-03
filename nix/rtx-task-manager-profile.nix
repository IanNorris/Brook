# Refresh Task Manager when an RTX build reuses an installed profile.
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }, base }:
let
  baseProfile = builtins.storePath base;
  taskManager = import ../tools/brook-task-manager-pkg { inherit pkgs; };
  profileManifest = "share/brook/profile.json";
  manifest = builtins.fromJSON (builtins.readFile "${baseProfile}/${profileManifest}");
  isTaskManager = package: package.name == taskManager.pname;
  packages = map (package:
    if isTaskManager package then package // {
      store = builtins.baseNameOf (toString taskManager);
      inherit (taskManager) version;
    } else package
  ) manifest.packages;
  updatedManifest = pkgs.writeText "profile.json" (builtins.toJSON (manifest // { inherit packages; }));
in
assert builtins.length (builtins.filter isTaskManager manifest.packages) == 1;
pkgs.runCommand "brook-rtx-task-manager-profile" {} ''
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
  ln -sfn ${updatedManifest} "$out/${profileManifest}"
''
