# Keep the frozen compatibility profile's original Settings derivation.
{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let base = import ../brook-settings-pkg { inherit pkgs; };
in base.overrideAttrs (old: {
  patches = (old.patches or []) ++ [ ./media-panel.patch ];
  postPatch = old.postPatch + ''
    cp ${../../src/shared/brook_taskbar_media.h} brook_taskbar_media.h
  '';
})
