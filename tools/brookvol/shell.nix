# Host-only environment for the BRKVOL1 prototype.
#   nix-shell tools/brookvol/shell.nix --run 'python3 tools/brookvol/test_brookvol.py'
{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let
  py = pkgs.python3.withPackages (p: [ p.cryptography ]);
in
pkgs.mkShellNoCC {
  name = "brookvol";
  packages = [ py ];
  BROOKVOL_LIBOQS = "${pkgs.liboqs}/lib/liboqs.so";
  BROOKVOL_VECTORS = "${pkgs.python3Packages.cryptography.passthru.vectors}";
}
