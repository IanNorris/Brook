{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-settings";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.pkg-config ];
  nativeCheckInputs = [ pkgs.xvfb-run ];
  buildInputs = [ pkgs.gtk3 ];
  postPatch = ''
    cp ${../../src/shared/brook_theme.h} brook_theme.h
    cp ${../../src/shared/brook_feature_control.h} brook_feature_control.h
    cp ${../../src/shared/brook_audio_control.h} brook_audio_control.h
    cp ${../../src/shared/brook_appearance.h} brook_appearance.h
    cp ${../../src/shared/brook_display_idle.h} brook_display_idle.h
    cp ${../../src/shared/brook_user_experience.h} brook_user_experience.h
    cp ${../../src/shared/brook_experience_config.h} brook_experience_config.h
    cp ${../../src/shared/brook_rain_preferences.h} brook_rain_preferences.h
    cp ${../../src/shared/brook_weather_preferences.h} brook_weather_preferences.h
    cp ${../../src/shared/brook_taskbar.h} brook_taskbar.h
    cp ${../../src/shared/brook_pointer.h} brook_pointer.h
    cp ${../../src/shared/input_preferences.h} input_preferences.h
    cp ${../../src/shared/brook_desktop_scale.h} brook_desktop_scale.h
    cp ${../../src/shared/brook_gtk_appearance.h} brook_gtk_appearance.h
    cp ${../../src/shared/brook_gtk_scroll.h} brook_gtk_scroll.h
    cp ${../../src/shared/brook_debug_pairing_ui.h} brook_debug_pairing_ui.h
  '';
  buildPhase = ''
    $CC -O2 -Wall -Wextra -Werror settings.c $(pkg-config --cflags --libs gtk+-3.0) -o brook-settings
  '';
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    $CC -O2 -Wall -Wextra -Werror settings-persistence-test.c $(pkg-config --cflags --libs gtk+-3.0) -o settings-persistence-test
    ./settings-persistence-test
    $CC -O2 -Wall -Wextra -Werror test_wheel_scroll.c $(pkg-config --cflags --libs gtk+-3.0) -o test-wheel-scroll
    HOME=$TMPDIR GDK_BACKEND=x11 NO_AT_BRIDGE=1 ${pkgs.xvfb-run}/bin/xvfb-run -a ./test-wheel-scroll
    $CC -O2 -Wall -Wextra -Werror features-page-test.c $(pkg-config --cflags --libs gtk+-3.0) -o test-features-page
    HOME=$TMPDIR GDK_BACKEND=x11 NO_AT_BRIDGE=1 ${pkgs.xvfb-run}/bin/xvfb-run -a ./test-features-page
    $CC -O2 -Wall -Wextra -Werror settings-weather-test.c $(pkg-config --cflags --libs gtk+-3.0) -o test-settings-weather
    HOME=$TMPDIR GDK_BACKEND=x11 NO_AT_BRIDGE=1 ${pkgs.xvfb-run}/bin/xvfb-run -a ./test-settings-weather
    $CC -O2 -Wall -Wextra -Werror remote-debugging-test.c $(pkg-config --cflags --libs gtk+-3.0) -o remote-debugging-test
    XDG_CONFIG_HOME=$TMPDIR GDK_BACKEND=x11 NO_AT_BRIDGE=1 ${pkgs.xvfb-run}/bin/xvfb-run -a ./remote-debugging-test
    runHook postCheck
  '';
  installPhase = ''
    mkdir -p $out/bin $out/share/applications $out/share/icons/hicolor/scalable/apps
    install -m755 brook-settings $out/bin/
    cp brook-settings.desktop $out/share/applications/
    cp ${../../data/icons/settings.svg} $out/share/icons/hicolor/scalable/apps/brook-settings.svg
  '';
}
