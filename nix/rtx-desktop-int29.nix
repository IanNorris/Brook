# Sequence 14 refresh of the installed sequence 13 Claude links profile.
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; } }:
let
  base = "/nix/store/dvzlqa3m132k0wxmaacgixlbvf7fxf5s-brook-rtx-desktop-claude-links";
  oldSteam = "/nix/store/73bijmjp2nx5a9f9k935cfnknlg80rdh-brook-steam-launcher-session-audio";
  previous = builtins.storePath oldSteam;
  steam = pkgs.runCommand "brook-steam-launcher-int29" {} ''
    mkdir -p "$out/bin" "$out/libexec"
    cp -a ${previous}/libexec/. "$out/libexec/"
    chmod u+w "$out/libexec"
    install -m644 ${../scripts/workloads/brook_steam_launcher.py} "$out/libexec/brook-steam.py.new"
    mv -f "$out/libexec/brook-steam.py.new" "$out/libexec/brook-steam.py"
    sed "s|${previous}|$out|g" ${previous}/bin/brook-steam > "$out/bin/brook-steam"
    chmod 755 "$out/bin/brook-steam"
    grep -Fq "$out/libexec/brook-steam.py" "$out/bin/brook-steam"
  '';
  settings = import ../tools/brook-settings-pkg { inherit pkgs; };
  wayland = pkgs.callPackage ../tools/waylandd-pkg {};
  stager = import ./closure-stage.nix { inherit pkgs; selectedProfiles = true; };
in
import ./rtx-desktop-swap.nix {
  inherit pkgs base;
  name = "brook-rtx-desktop-int29";
  swaps = [
    [ oldSteam steam ]
    [ "/nix/store/zjhdaxxbx4j064l2mi6lg45mihm9k8m4-brook-settings-0.1" settings ]
    [ "/nix/store/irh5wnxf2ccv2jxx338sigbg0c4v7i7p-waylandd-brook-0.1-brook" wayland ]
    [ "/nix/store/5v9msm9qv41y2acjmc6x5lxsp55kqfbi-brook-stage-profile" stager ]
  ];
}
