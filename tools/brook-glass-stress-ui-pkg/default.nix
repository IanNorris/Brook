{ pkgs ? import ../../nix/nixpkgs.nix {}
, runner ? import ../brook-glass-stress-pkg { inherit pkgs; }
}:
pkgs.stdenv.mkDerivation {
  pname = "brook-glass-stress-ui";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.pkg-config pkgs.wayland-scanner pkgs.desktop-file-utils ];
  buildInputs = [ pkgs.gtk3 pkgs.json-glib pkgs.wayland ];
  buildPhase = ''
    runHook preBuild
    cp ${../../src/shared/brook_theme.h} brook_theme.h
    cp ${../../src/shared/brook_gtk_scroll.h} brook_gtk_scroll.h
    protocol=${../waylandd-pkg/protocols/brook-glass-material-v1.xml}
    wayland-scanner client-header "$protocol" brook-glass-material-v1.h
    wayland-scanner private-code "$protocol" brook-glass-material-v1.c
    $CC -std=c11 -O2 -Wall -Wextra -Werror \
      -DSTRESS_RUNNER='"'${runner}'/bin/brook-glass-stress"' \
      ui.c brook-glass-material-v1.c \
      $(pkg-config --cflags --libs gtk+-3.0 json-glib-1.0 wayland-client) \
      -lm -o brook-glass-stress-ui
    runHook postBuild
  '';
  doCheck = pkgs.stdenv.buildPlatform.canExecute pkgs.stdenv.hostPlatform;
  checkPhase = ''
    runHook preCheck
    desktop-file-validate org.brook.GlassStress.desktop
    ./brook-glass-stress-ui --self-test
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 brook-glass-stress-ui "$out/bin/brook-glass-stress-ui"
    install -Dm644 org.brook.GlassStress.desktop "$out/share/applications/org.brook.GlassStress.desktop"
    runHook postInstall
  '';
}
