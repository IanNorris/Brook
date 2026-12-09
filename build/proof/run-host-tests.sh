#!/usr/bin/env bash
# Host-native suite (src/tests/host), excluding the stress label.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
W=/nix/store/nhhpg2x93zqadsvj327pj9qrcgzdzm1d-clang-wrapper-18.1.8/bin
export PATH=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin:"$PATH"
export BROOK_DESKTOP_FONT_TTF=/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf
exec 9>/tmp/brook-build.lock
flock 9
CC=$W/clang CXX=$W/clang++ cmake -S src/tests/host -B build/host-tests -G Ninja -DCMAKE_BUILD_TYPE=Release \
  > build/proof/host-configure.log 2>&1
cmake --build build/host-tests -j8 > build/proof/host-build.log 2>&1
ctest --test-dir build/host-tests -LE stress -j8 --output-on-failure > build/proof/host-ctest.log 2>&1
