{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-gallery";
  version = "0.1";
  src = ./.;
  postPatch = ''
    cp ${../../src/shared/brook_appearance.h} brook_appearance.h
    cp ${../../src/shared/brook_gtk_appearance.h} brook_gtk_appearance.h
  '';
  nativeBuildInputs = [ pkgs.pkg-config pkgs.makeWrapper ];
  buildInputs = [ pkgs.gtk3 pkgs.json-glib ];
  buildPhase = ''
    $CC -O2 -Wall -Wextra -Werror gallery.c flathub_page.c $(pkg-config --cflags --libs gtk+-3.0 gio-2.0 json-glib-1.0) -o brook-gallery
  '';
  installPhase = ''
    mkdir -p $out/bin $out/share/applications $out/share/icons/hicolor/scalable/apps
    install -m755 brook-gallery $out/bin/
    mkdir -p $out/libexec
    makeWrapper ${pkgs.python3}/bin/python3 $out/libexec/brook-flathub-catalog \
      --add-flags "$out/libexec/flathub_catalog.py"
    install -m644 flathub_catalog.py $out/libexec/
    wrapProgram $out/bin/brook-gallery --set BROOK_FLATHUB_CATALOG "$out/libexec/brook-flathub-catalog"
    cp brook-gallery.desktop $out/share/applications/
    cp ${../../data/icons/applications.svg} $out/share/icons/hicolor/scalable/apps/brook-gallery.svg
  '';
}
