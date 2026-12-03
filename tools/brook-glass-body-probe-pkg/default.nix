{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-glass-body-probe";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.pkg-config pkgs.wayland-scanner ];
  buildInputs = [ pkgs.gtk3 pkgs.wayland ];
  buildPhase = ''
    protocol=${../waylandd-pkg/protocols/brook-glass-material-v1.xml}
    wayland-scanner client-header "$protocol" brook-glass-material-v1.h
    wayland-scanner private-code "$protocol" brook-glass-material-v1.c
    $CC -O2 -Wall -Wextra -Werror probe.c brook-glass-material-v1.c \
      $(pkg-config --cflags --libs gtk+-3.0 wayland-client) -o brook-glass-body-probe
  '';
  installPhase = ''
    install -Dm755 brook-glass-body-probe "$out/bin/brook-glass-body-probe"
  '';
}
