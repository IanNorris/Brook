# int30c profile refresh over the sequence 16 int30a profile:
# - Gallery with the Flathub polish, serialized installs and the adaptive start size
#   (codex/gallery-ux 4aa56230..f037c5d5). brook-apps and brook-steam keep their int30a paths.
# waylandd/brook-xwm with the shared transient placement ship in the set's /boot/bin, as in int30a.
#   nix-build nix/rtx-desktop-int30c.nix
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base ? "/nix/store/5vzbbkkj59znkq8g159lacli72sm0rgy-brook-rtx-desktop-int30a"
, name ? "brook-rtx-desktop-int30c" }:
let
  gallery = pkgs.callPackage ../tools/brook-gallery-pkg {};
in
import ./rtx-desktop-swap.nix {
  inherit pkgs base name;
  swaps = [
    [ "/nix/store/mzacj8yknkx00d3z6y1s484659dbqppg-brook-gallery-0.1" gallery ]
  ];
}
