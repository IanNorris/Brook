#!/usr/bin/env bash
# Fresh generic Dell kernel for the unified candidate (Option A, no managed updater).
# Options follow the keyless pairing measurement (2a2f6fba build-generic-pairing-kernel.sh):
# generic install (keyless, bridge v3 implied, operators only from the ESP handoff),
# pairing runtime on, -O2 Release under the generic loader's 16 MiB ELF limit.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
proof="$root/build/proof"
build="$root/build/dell-unified-kernel"
cd "$root"
test "$(sha256sum src/third_party/fatfs/source/ff.c | cut -d' ' -f1)" = \
    dbeae3d7d22dbc070983e31af897fa5e43d29c726a0a240fe9589ffe2ec0ef1e
exec 9>/tmp/brook-build.lock
flock 9
test "$(awk '$1 == "MemAvailable:" {print $2}' /proc/meminfo)" -ge 8388608
export PATH=/nix/store/gjr7w8v2gqr7xx2h3h9782qhfmc4n44a-clang-18.1.8/bin:/nix/store/4cxwfdassdmaq3v4jrd7704mvclaamjb-lld-18.1.8/bin:"$PATH"
export BROOK_CLANG_RESOURCE_DIR=/nix/store/2c5sf1kmfpnavh5glrxkzbszsfr3jcdx-clang-18.1.8-lib/lib/clang/18
export BROOK_DESKTOP_FONT_TTF=/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf
export HACK_FONT_TTF=/nix/store/yk54s5wvkxwlzcsj16w8sgsf8x62s9p6-hack-font-3.003/share/fonts/truetype/Hack-Regular.ttf
export PATH=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin:"$PATH"
git rev-parse HEAD > "$proof/kernel-build-source.txt"
cmake -S src/kernel -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/kernel-x86_64-clang.cmake" \
  -DBROOK_GENERIC_INSTALL=ON -DBROOK_GENERIC_PAIRING_RUNTIME=ON \
  -DBROOK_KERNEL_OPTIMIZE_SIZE=OFF -DBROOK_NV_GSP=OFF -DBROOK_NV_DISPLAY=OFF \
  -DBROOK_MULTI_OUTPUT=ON -DBROOK_REGISTER_TEST_HOOKS=OFF \
  -DBROOK_QEMU_LEGACY_OUTBOUND_DEBUG=OFF -DBROOK_BRIDGE_V3_OPERATOR_KEYS_FILE= \
  >"$proof/kernel-build.log" 2>&1
# Two builds: the second links the real symbol table.
cmake --build "$build" -j6 >>"$proof/kernel-build.log" 2>&1
cmake --build "$build" -j6 >>"$proof/kernel-build.log" 2>&1
grep -E '^BROOK_' "$build/CMakeCache.txt" > "$proof/kernel-options.txt"
size=$(stat -c %s "$build/BROOK.elf")
test "$size" -le 16777216
{ sha256sum "$build/BROOK.elf"; echo "size $size (limit 16777216, headroom $((16777216 - size)))"; \
  (cd "$build/drivers" && sha256sum *.mod); } | tee "$proof/kernel.sha256"
