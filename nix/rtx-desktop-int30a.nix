# int30a profile refresh over the installed sequence 15 Flatpak profile:
# - Gallery with the Flatpak launch repair and the FileChooser fallback (and its patched flatpak),
# - brook-apps with the Flatpak launcher packaging,
# - brook-steam with PROTON_USE_WOW64=1 for Steam and every Proton child.
#   nix-build nix/rtx-desktop-int30a.nix
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base ? "/nix/store/4z3c41q0dz6n5a4xdj1m50bw0r3vcn6n-brook-rtx-desktop-seq15-flatpak"
, name ? "brook-rtx-desktop-int30a" }:
let
  oldSteam = "/nix/store/j68azdchpxzvbfgfkw5wvj9vcmz4qp0r-brook-steam-launcher-int29";
  previous = builtins.storePath oldSteam;
  steam = pkgs.runCommand "brook-steam-launcher-int30a" {} ''
    mkdir -p "$out/bin" "$out/libexec"
    cp -a ${previous}/libexec/. "$out/libexec/"
    chmod u+w "$out/libexec"
    install -m644 ${../scripts/workloads/brook_steam_launcher.py} "$out/libexec/brook-steam.py.new"
    mv -f "$out/libexec/brook-steam.py.new" "$out/libexec/brook-steam.py"
    grep -Fq "PROTON_USE_WOW64='1'" "$out/libexec/brook-steam.py"
    sed "s|${previous}|$out|g" ${previous}/bin/brook-steam > "$out/bin/brook-steam"
    chmod 755 "$out/bin/brook-steam"
    grep -Fq "$out/libexec/brook-steam.py" "$out/bin/brook-steam"
  '';
  gallery = pkgs.callPackage ../tools/brook-gallery-pkg {};
  apps = pkgs.callPackage ../tools/brook-apps-pkg {};
in
import ./rtx-desktop-swap.nix {
  inherit pkgs base name;
  swaps = [
    [ oldSteam steam ]
    [ "/nix/store/8qvd70zq6hqk4xs9yfqxkp0acfc0c2i6-brook-gallery-0.1" gallery ]
    [ "/nix/store/h1s530jd111l1382pmaxhq6qfd6vf24d-brook-apps-0.1" apps ]
  ];
}
