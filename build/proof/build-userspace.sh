#!/usr/bin/env bash
# Userspace components for the unified Dell candidate, built from this worktree.
# BRKPAIR.ELF: scripts/build_debug_pairing_worker.py with the pinned static BoringSSL provider.
# CWSHELL.ELF: matched Clearwater shell (pairing wire), recipe of 2a2f6fba build-cwshell-local-body.sh.
# debug: the local "debug enable" console stub (tools/debug_pairing_console.c).
# Settings is built separately with nix (tools/brook-settings-pkg) against the Dell closure.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
proof="$root/build/proof"
out=${1:?output directory}
cd "$root"
mkdir -p "$out"
musl=/nix/store/i776s8q2ccmg2nph1jcvv687nnp91zfr-x86_64-unknown-linux-musl-gcc-wrapper-15.2.0/bin
provider=/data/Programming/Codex/Brook/build/dell-debug-pairing/build/proof/provider
font_python=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
export BROOK_DESKTOP_FONT_TTF=/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf
export HACK_FONT_TTF=/nix/store/yk54s5wvkxwlzcsj16w8sgsf8x62s9p6-hack-font-3.003/share/fonts/truetype/Hack-Regular.ttf
exec 9>/tmp/brook-build.lock
flock 9
test "$(awk '$1 == "MemAvailable:" {print $2}' /proc/meminfo)" -ge 8388608

rm -f "$out/BRKPAIR.ELF"
"$font_python" scripts/build_debug_pairing_worker.py --generic --provider "$provider" \
    --compiler "$musl/x86_64-unknown-linux-musl-g++" --output "$out/BRKPAIR.ELF" > "$proof/worker-build.log" 2>&1

"$musl/x86_64-unknown-linux-musl-gcc" -static -Os -s -Wall -Wextra -Werror -iquote tools -iquote src/shared \
    tools/debug_pairing_console.c -o "$out/debug" > "$proof/debug-console-build.log" 2>&1

dbus_pc=/nix/store/ljl1z3pyygqrkq7y0npv375gkzg581lh-dbus-static-x86_64-unknown-linux-musl-1.16.2-dev/lib/pkgconfig
png=/nix/store/h8ckkpysy551qnc5cdb405d3310kkjiw-libpng-apng-static-x86_64-unknown-linux-musl-1.6.56
png_dev=/nix/store/3r3c8k2k6kl7sk1xzj8h9kf07dswk0z4-libpng-apng-static-x86_64-unknown-linux-musl-1.6.56-dev
zlib=/nix/store/dpllsnaxkx7q232hqz3gxfgarzfbcskb-zlib-static-x86_64-unknown-linux-musl-1.3.2
zlib_dev=/nix/store/dlyspzsw1rx595gbiiqn9xy2llql42jf-zlib-static-x86_64-unknown-linux-musl-1.3.2-dev
dbus=/nix/store/g6a7agib4hbnvqcny05fk8dfjplw8nkb-dbus-1.16.2
shell="$root/build/cwshell"
rm -rf "$shell"
PKG_CONFIG_LIBDIR="$dbus_pc" cmake -S tools/clearwater-shell-pkg -B "$shell" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
  -DCMAKE_CXX_COMPILER="$musl/x86_64-unknown-linux-musl-g++" -DCMAKE_LINK_SEARCH_START_STATIC=ON \
  -DBROOK_ROOT="$root" -DPython3_EXECUTABLE="$font_python" \
  -DBROOK_TEST_DBUS_CONFIG="$dbus/share/dbus-1/session.conf" \
  -DBROOK_DESKTOP_FONT_TTF="$BROOK_DESKTOP_FONT_TTF" -DBROOK_MONO_FONT_TTF="$HACK_FONT_TTF" \
  -DPNG_LIBRARY="$png/lib/libpng.a" -DPNG_PNG_INCLUDE_DIR="$png_dev/include" \
  -DZLIB_LIBRARY="$zlib/lib/libz.a" -DZLIB_INCLUDE_DIR="$zlib_dev/include" >"$proof/cwshell.log" 2>&1
cmake --build "$shell" -j8 >>"$proof/cwshell.log" 2>&1
cp "$shell/CWSHELL.ELF" "$out/CWSHELL.ELF"
"$musl/x86_64-unknown-linux-musl-strip" --strip-debug "$out/CWSHELL.ELF"
(cd "$out" && sha256sum BRKPAIR.ELF CWSHELL.ELF debug && stat -c '%n %s' BRKPAIR.ELF CWSHELL.ELF debug) | tee "$proof/userspace.sha256"
