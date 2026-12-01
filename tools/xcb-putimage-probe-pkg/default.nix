{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-xcb-putimage-probe";
  version = "1";
  src = ./.;
  buildInputs = [ pkgs.xorg.libxcb ];
  nativeBuildInputs = [ pkgs.pkg-config ];
  buildPhase = ''
    $CC -O2 -Wall -Wextra -Werror xcb-putimage-probe.c $(pkg-config --cflags --libs xcb) -o brook-xcb-putimage-probe
  '';
  installPhase = ''
    mkdir -p $out/bin
    cp brook-xcb-putimage-probe $out/bin/
  '';
}
