{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let
  nativeX86Linux = pkgs.stdenv.buildPlatform.system == "x86_64-linux"
    && pkgs.stdenv.hostPlatform.system == "x86_64-linux";
  stdenv = if nativeX86Linux then pkgs.pkgsStatic.stdenv else pkgs.pkgsCross.musl64.stdenv;
in stdenv.mkDerivation {
  pname = "brook-clearwater-supervisor";
  version = "0.1";
  dontUnpack = true;
  nativeBuildInputs = [ pkgs.python3 ];
  buildPhase = ''
    $CC -std=c11 -O2 -Wall -Wextra -Werror -static -I${../../src/shared} \
      ${./clearwater_supervisor.c} -o CWSUP.ELF
    python3 ${./clearwater_supervisor_test.py} ./CWSUP.ELF
  '';
  installPhase = ''
    install -Dm755 CWSUP.ELF "$out/bin/CWSUP.ELF"
  '';
}
