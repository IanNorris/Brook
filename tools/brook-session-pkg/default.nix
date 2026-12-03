# The compatibility session bus is a desktop service, not an app descendant.
{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let testPython = pkgs.python3.withPackages (ps: [ ps.pygobject3 ]);
in pkgs.runCommandCC "brook-session-dbus-1" {
  nativeBuildInputs = [ pkgs.pkg-config ];
  buildInputs = [ pkgs.glib pkgs.libice pkgs.libsm pkgs.xorgproto ];
  meta = {
    description = "Brook desktop session D-Bus and shutdown inhibitor service";
    inherit (pkgs.dbus.meta) license;
    platforms = [ "x86_64-linux" ];
  };
} ''
  mkdir -p $out/bin
  # Keep a stable executable basename for the kernel shell's run --once check.
  cp ${pkgs.dbus}/bin/dbus-daemon $out/bin/brook-dbus
  # Brook does not populate Linux's /etc/dbus-1. Ship the upstream session
  # policy beside the stable executable and select it explicitly at startup.
  cp ${pkgs.dbus}/share/dbus-1/session.conf $out/bin/brook-session.conf
  substituteInPlace "$out/bin/brook-session.conf" \
    --replace-fail '<standard_session_servicedirs />' \
      '<standard_session_servicedirs /><servicedir>/nix/profile/share/dbus-1/services</servicedir>'
  cp ${./login1-bus.conf} $out/bin/brook-login1-bus.conf
  { printf '#!%s/bin/bash\n' '${pkgs.bash}'; cat ${./start-login1.sh}; } > $out/bin/hardware-login1
  chmod +x $out/bin/hardware-login1
  cp ${../../src/shared/shutdown_inhibit_abi.h} shutdown_inhibit_abi.h
  $CC -O2 -Wall -Wextra -Werror -I. ${./login1.c} \
    $(pkg-config --cflags --libs gio-unix-2.0) -o $out/bin/brook-login1
  fixture="$PWD/login1-test"
  mkdir -p "$fixture"
  cp ${./test_login1.c} "$fixture/test_login1.c"
  cp ${./login1.c} "$fixture/login1.c"
  $CC -O2 -Wall -Wextra -Werror -I. "$fixture/test_login1.c" \
    $(pkg-config --cflags --libs gio-unix-2.0) -o "$fixture/login1"
  GI_TYPELIB_PATH=${pkgs.glib.bin}/lib/girepository-1.0 \
    ${testPython}/bin/python3 ${./test_login1.py} ${pkgs.dbus}/bin/dbus-daemon \
    "$fixture/login1" ${./login1-bus.conf}
  cp ${./xsmp-shutdown.h} xsmp-shutdown.h
  $CC -std=c11 -O2 -Wall -Wextra -Werror -I. \
    ${./xsmp-shutdown.c} ${./test_xsmp_shutdown.c} -o test-xsmp-shutdown
  ./test-xsmp-shutdown
  cp ${./xsmp-session.h} xsmp-session.h
  $CC -std=c11 -O2 -Wall -Wextra -Werror -I. \
    ${./xsmp-shutdown.c} ${./xsmp-session.c} ${./test_xsmp_transport.c} \
    $(pkg-config --cflags --libs ice sm) -Wl,--wrap=syscall -o test-xsmp-transport
  ./test-xsmp-transport
  ./test-xsmp-transport --brook
  $CC -std=c11 -O2 -Wall -Wextra -Werror -I. \
    ${./xsmp-shutdown.c} ${./xsmp-session.c} ${./xsmp-manager.c} \
    $(pkg-config --cflags --libs ice sm) -o $out/bin/brook-xsmp
  { printf '#!%s/bin/bash\n' '${pkgs.bash}'
    printf 'set -- %s/bin/brook-xsmp\n' "$out"
    cat ${./start-xsmp.sh}
  } > "$out/bin/hardware-xsmp"
  chmod +x "$out/bin/hardware-xsmp"
  $out/bin/brook-dbus --version
''
