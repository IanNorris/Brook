{ pkgs ? import ../../nix/nixpkgs.nix {} }:

(pkgs.mesa.override {
  galliumDrivers = [ "llvmpipe" "virgl" ];
  vulkanDrivers = [ "nouveau" ];
}).overrideAttrs (old: {
  patches = (old.patches or [ ]) ++ [ ./prefer-large-va.patch ];
})
