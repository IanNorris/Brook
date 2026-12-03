{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let
  operationsPython = pkgs.python3.withPackages (ps: [ ps.pygobject3 ]);
  cataloguePython = pkgs.python3.withPackages (ps: [ ps.pillow ]);
  apps = import ../brook-apps-pkg { inherit pkgs; };
  # Brook has no AccountsService/Malcontent system service. In this pinned
  # Flatpak release enabling Malcontent blocks even per-user app deployments
  # when the system bus is absent.
  # Bubblewrap 0.11 resolves the destination after binding a user namespace
  # token. 0.12 opens the bind mount directly and supports Brook's typed token.
  bubblewrap = pkgs.bubblewrap.overrideAttrs (final: {
    version = "0.12.0";
    src = pkgs.fetchFromGitHub {
      owner = "containers";
      repo = "bubblewrap";
      rev = "v${final.version}";
      hash = "sha256-VnhJ5bej3/GTHcU8+AkyR7f3J0KKDuoc94SFxo4grhk=";
    };
  });
  xdg-dbus-proxy = pkgs.xdg-dbus-proxy.overrideAttrs (old: {
    patches = (old.patches or []) ++ [ ./xdg-dbus-proxy-shutdown-peer.patch ];
    postPatch = (old.postPatch or "") + ''
      cp ${../../src/shared/shutdown_inhibit_abi.h} shutdown_inhibit_abi.h
    '';
  });
  flatpak = (pkgs.flatpak.override { inherit bubblewrap xdg-dbus-proxy; withMalcontent = false; }).overrideAttrs (old: {
    patches = (old.patches or []) ++ [
      ./flatpak-proxy-fat-root.patch
      ./flatpak-runtime-graphics-env.patch
    ];
  });
  typelibPath = pkgs.lib.makeSearchPath "lib/girepository-1.0" [ flatpak pkgs.ostree pkgs.glib ];
  libraryPath = pkgs.lib.makeLibraryPath [ flatpak pkgs.ostree ];
  # OSTree can unpack large deltas into GLib's temporary directory. Brook's
  # default /tmp is a small RAM filesystem. Use the desktop user's disk cache.
  diskScratch = ''
    if [ -z "''${TMPDIR:-}" ] || [ "$TMPDIR" = /tmp ]; then
      if [ -n "''${XDG_CACHE_HOME:-}" ] || [ -n "''${HOME:-}" ]; then
        scratch="''${XDG_CACHE_HOME:-$HOME/.cache}/brook-flatpak-tmp"
        if ${pkgs.coreutils}/bin/mkdir -m 700 -p "$scratch"; then
          export TMPDIR="$scratch"
        fi
      fi
    fi
  '';
in
pkgs.stdenv.mkDerivation {
  pname = "brook-gallery";
  version = "0.1";
  src = ./.;
  postPatch = ''
    cp ${../../src/shared/brook_appearance.h} brook_appearance.h
    cp ${../../src/shared/brook_gtk_appearance.h} brook_gtk_appearance.h
  '';
  nativeBuildInputs = [ pkgs.pkg-config pkgs.makeWrapper operationsPython ];
  buildInputs = [ pkgs.gtk3 pkgs.json-glib ];
  buildPhase = ''
    $CC -O2 -Wall -Wextra -Werror gallery.c flathub_page.c flathub_actions.c $(pkg-config --cflags --libs gtk+-3.0 gio-2.0 json-glib-1.0) -o brook-gallery
  '';
  doCheck = true;
  checkPhase = ''
    GI_TYPELIB_PATH="${typelibPath}" LD_LIBRARY_PATH="${libraryPath}" \
      ${operationsPython}/bin/python3 -m unittest -v test_flathub_ops
    ${cataloguePython}/bin/python3 -m unittest -v test_flathub_catalog
    portalTestData="$TMPDIR/brook-portal-test"
    mkdir -p "$portalTestData/dbus-1/services"
    cat > "$portalTestData/dbus-1/services/org.freedesktop.portal.Desktop.service" <<SERVICE
    [D-BUS Service]
    Name=org.freedesktop.portal.Desktop
    Exec=${operationsPython}/bin/python3 $PWD/portal_stub.py
    SERVICE
    XDG_DATA_DIRS="$portalTestData" GI_TYPELIB_PATH="${typelibPath}" \
      ${pkgs.dbus}/bin/dbus-run-session --config-file=${pkgs.dbus}/share/dbus-1/session.conf \
      -- ${operationsPython}/bin/python3 -m unittest -v test_portal_stub
  '';
  installPhase = ''
    mkdir -p $out/bin $out/share/applications $out/share/icons/hicolor/scalable/apps
    install -m755 brook-gallery $out/bin/
    mkdir -p $out/libexec
    makeWrapper ${cataloguePython}/bin/python3 $out/libexec/brook-flathub-catalog \
      --add-flags "$out/libexec/flathub_catalog.py"
    install -m644 flathub_catalog.py flathub_ops.py flathub.flatpakrepo portal_stub.py shutdown_inhibit.py $out/libexec/
    makeWrapper ${operationsPython}/bin/python3 $out/libexec/brook-flathub-operations \
      --add-flags "$out/libexec/flathub_ops.py ${apps}/bin/brook-apps-index" \
      --prefix GI_TYPELIB_PATH : "${typelibPath}" \
      --prefix LD_LIBRARY_PATH : "${libraryPath}" \
      --run ${pkgs.lib.escapeShellArg diskScratch} \
      --set-default SSL_CERT_FILE "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt"
    makeWrapper ${operationsPython}/bin/python3 $out/libexec/brook-portal-stub \
      --add-flags "$out/libexec/portal_stub.py" \
      --prefix GI_TYPELIB_PATH : "${typelibPath}"
    mkdir -p $out/share/dbus-1/services
    # Electron's Zypak integration uses Flatpak's own Spawn portal. This
    # service is separate from Brook's desktop Settings/OpenURI stub.
    ln -s ${flatpak}/share/dbus-1/services/org.freedesktop.portal.Flatpak.service \
      $out/share/dbus-1/services/
    cat > $out/share/dbus-1/services/org.freedesktop.portal.Desktop.service <<SERVICE
    [D-BUS Service]
    Name=org.freedesktop.portal.Desktop
    Exec=$out/libexec/brook-portal-stub
    SERVICE
    cat > $out/share/dbus-1/services/org.gnome.SessionManager.service <<SERVICE
    [D-BUS Service]
    Name=org.gnome.SessionManager
    Exec=$out/libexec/brook-portal-stub --session-manager
    SERVICE
    makeWrapper ${flatpak}/bin/flatpak $out/bin/flatpak \
      --unset FONTCONFIG_FILE --unset FONTCONFIG_PATH --unset GSETTINGS_SCHEMA_DIR \
      --run ${pkgs.lib.escapeShellArg diskScratch} \
      --set-default SSL_CERT_FILE "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt"
    wrapProgram $out/bin/brook-gallery \
      --set BROOK_FLATHUB_CATALOG "$out/libexec/brook-flathub-catalog" \
      --set BROOK_FLATHUB_OPERATIONS "$out/libexec/brook-flathub-operations"
    cp brook-gallery.desktop $out/share/applications/
    cp ${../../data/icons/applications.svg} $out/share/icons/hicolor/scalable/apps/brook-gallery.svg
  '';
}
