{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-photos";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.pkg-config pkgs.gdk-pixbuf.dev ];
  buildInputs = [ pkgs.gtk3 ];
  postPatch = ''
    cp ${../../src/shared/brook_theme.h} brook_theme.h
    cp ${../../src/shared/brook_appearance.h} brook_appearance.h
  '';
  # WebP is in the .desktop MimeType list but not among gdk-pixbuf's own
  # loaders. Photos points GDK_PIXBUF_MODULE_FILE at a merged cache unless
  # the session already sets one (no wrapper: it would also inject dconf).
  buildPhase = ''
    runHook preBuild
    loaders=lib/gdk-pixbuf-2.0/2.10.0/loaders
    gdk-pixbuf-query-loaders ${pkgs.gdk-pixbuf}/$loaders/*.so ${pkgs.webp-pixbuf-loader}/$loaders/*.so > loaders.cache
    grep -q '"webp"' loaders.cache
    $CC -DPHOTOS_LOADERS_CACHE="\"$out/lib/brook-photos/loaders.cache\"" \
       -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE photos.c loader.c strip_layout.c markup.c \
      $(pkg-config --cflags --libs gtk+-3.0) -lm -o brook-photos
    runHook postBuild
  '';
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    $CC -std=c11 -O2 -Wall -Wextra -Werror test_strip_layout.c strip_layout.c -lm -o test-strip-layout
    ./test-strip-layout
    $CC -std=c11 -O2 -Wall -Wextra -Werror test_markup.c markup.c -lm -o test-markup
    ./test-markup
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 brook-photos $out/bin/brook-photos
    install -Dm644 loaders.cache $out/lib/brook-photos/loaders.cache
    install -Dm644 org.brook.Photos.desktop $out/share/applications/org.brook.Photos.desktop
    runHook postInstall
  '';
}
