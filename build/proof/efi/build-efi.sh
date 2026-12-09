#!/usr/bin/env bash
# Build two loaders from the frozen production EFI source copy (efi-production-r3/src):
#  1. control: the approved production public key, which must reproduce 3e472c44... exactly;
#  2. fixture: the disposable 9 Dec fixture key, for KVM only. Never for hardware.
# The production EFI file itself is never modified; the control proves the fixture loader
# differs from production only by its pinned key.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src="$here/src"
fixture_pub=${1:?fixture raw public key}
production_hex=f0a1736ba2cafb742f2fd771fc6821f5c7d1d2687d90a5ccfc0f4a80292709ae
production_efi=3e472c443b13fb6c3f4b63c72b33b9ffd696e94664964f6facd98afdd6bf1022
test "$(wc -c < "$fixture_pub")" -eq 32
fixture_hex=$(od -An -tx1 -v "$fixture_pub" | tr -d ' \n')
test "$fixture_hex" != "$production_hex"
exec 9>/tmp/brook-build.lock
flock 9
export PATH=/nix/store/gjr7w8v2gqr7xx2h3h9782qhfmc4n44a-clang-18.1.8/bin:/nix/store/4cxwfdassdmaq3v4jrd7704mvclaamjb-lld-18.1.8/bin:/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin:"$PATH"
export BROOK_CLANG_RESOURCE_DIR=/nix/store/2c5sf1kmfpnavh5glrxkzbszsfr3jcdx-clang-18.1.8-lib/lib/clang/18
unset BROOK_DESKTOP_FONT_TTF
ninja=/nix/store/vvg707j9xgklk7j4yqa8s8zxzpgwypsq-ninja-1.13.2/bin/ninja
cmake=/nix/store/m3n8qqvdqp3mbbkj7gx7jky3xdn6cpfz-cmake-4.1.6/bin/cmake
# The r3 production loader was linked with this fixed PE timestamp (efi-production-r3 CMakeCache).
linker_flags="/nodefaultlib /subsystem:efi_application /timestamp:1796443227"
for variant in control fixture; do
    key=$production_hex
    [[ $variant == fixture ]] && key=$fixture_hex
    out="$here/build-$variant"
    rm -rf "$out"
    "$cmake" -S "$src/src/bootloader" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_MAKE_PROGRAM="$ninja" -DCMAKE_EXE_LINKER_FLAGS="$linker_flags" \
        -DCMAKE_TOOLCHAIN_FILE="$src/cmake/toolchains/uefi-x86_64-clang.cmake" \
        -DBROOK_GENERIC_BOOT_PUBLIC_KEY="$key" > "$here/$variant.log" 2>&1
    "$cmake" --build "$out" --target bootloader_generic_dell -j2 >> "$here/$variant.log" 2>&1
done
control=$(sha256sum "$here/build-control/BROOKGEN.efi" | cut -d' ' -f1)
test "$control" = "$production_efi" || { echo "control did not reproduce production EFI: $control" >&2; exit 1; }
cp "$here/build-fixture/BROOKGEN.efi" "$here/BROOKGEN-fixture-9dec.efi"
python3 - "$here/BROOKGEN-fixture-9dec.efi" "$fixture_pub" "$production_hex" <<'PY'
from pathlib import Path
from sys import argv
efi = Path(argv[1]).read_bytes()
key = Path(argv[2]).read_bytes()
assert efi.count(key) == 2, "fixture key must be pinned for pair and capsule verification"
assert bytes.fromhex(argv[3]) not in efi, "production key must be absent from the fixture loader"
PY
{ echo "control_reproduces_production $control"; sha256sum "$here/BROOKGEN-fixture-9dec.efi"; } | tee "$here/EFI.sha256"
