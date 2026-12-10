#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
device_tip=d2ea69905c244857fde4ff56ca39725c92b018fb
builder_tip=8bd92f6781c41c3cca9db4048908c0c6d7af22ea
builder="$root/../dell-aux-diagnostics-builder-10dec"
donor="$root/../dell-unified-9dec"
source_image=/data/Programming/Brook/dell-smoke/unified-9dec/initrd/default.img
build="$root/build/dell-diagnostic-kernel"
proof="$root/build/proof"
output="$root/build/unsigned-dell-input-diagnostics-d2ea6990"
# Later commits may touch proof files only; the built sources must be the device tip.
git diff --quiet "$device_tip" HEAD -- src/kernel src/drivers src/shared src/bootloader cmake scripts
test "$(git -C "$builder" rev-parse HEAD)" = "$builder_tip"
test -z "$(git status --porcelain --untracked-files=no)"
test -z "$(git -C "$builder" status --porcelain --untracked-files=no)"
test ! -e "$output"
test "$(sha256sum "$source_image" | cut -d' ' -f1)" = 91d5b368a73063410fadae33bf33e7928c9e85aef55c932506ecec9048d44e8c
export PATH=/nix/store/gjr7w8v2gqr7xx2h3h9782qhfmc4n44a-clang-18.1.8/bin:/nix/store/4cxwfdassdmaq3v4jrd7704mvclaamjb-lld-18.1.8/bin:/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin:"$PATH"
export BROOK_CLANG_RESOURCE_DIR=/nix/store/2c5sf1kmfpnavh5glrxkzbszsfr3jcdx-clang-18.1.8-lib/lib/clang/18
export BROOK_DESKTOP_FONT_TTF=/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf
export HACK_FONT_TTF=/nix/store/yk54s5wvkxwlzcsj16w8sgsf8x62s9p6-hack-font-3.003/share/fonts/truetype/Hack-Regular.ttf
export PYTHONDONTWRITEBYTECODE=1
if [[ ${1:-} == --fat-only ]]; then
    test "$(sha256sum "$build/BROOK.elf" | cut -d' ' -f1)" = "${BROOK_DIAG_KERNEL_SHA256:?pin the linked kernel}"
else
    if ! test -f src/third_party/fatfs/source/ff.c; then
        cp -a "$donor/src/third_party/fatfs/source" src/third_party/fatfs/
    fi
    test "$(sha256sum src/third_party/fatfs/source/ff.c | cut -d' ' -f1)" = dbeae3d7d22dbc070983e31af897fa5e43d29c726a0a240fe9589ffe2ec0ef1e
    diff -qr "$donor/src/third_party/fatfs/source" src/third_party/fatfs/source
    exec 9>/tmp/brook-build.lock
    flock 9
    test "$(awk '$1 == "MemAvailable:" {print $2}' /proc/meminfo)" -ge 8388608
    cmake -S src/kernel -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/kernel-x86_64-clang.cmake" \
        -DBROOK_GENERIC_INSTALL=ON -DBROOK_GENERIC_PAIRING_RUNTIME=ON \
        -DBROOK_KERNEL_OPTIMIZE_SIZE=ON -DBROOK_NV_GSP=OFF -DBROOK_NV_DISPLAY=OFF \
        -DBROOK_MULTI_OUTPUT=ON -DBROOK_REGISTER_TEST_HOOKS=OFF \
        -DBROOK_QEMU_LEGACY_OUTBOUND_DEBUG=OFF -DBROOK_BRIDGE_V3_OPERATOR_KEYS_FILE=
    cmake --build "$build" -j8
    cmake --build "$build" -j8
fi
size=$(stat -c %s "$build/BROOK.elf")
test "$size" -le 8388608

scratch=$(mktemp -d "$root/build/unsigned-dell-input-diagnostics.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/modules" "$scratch/normal" "$scratch/skip" "$scratch/imports"
cp "$build/BROOK.elf" "$scratch/BROOK.elf"
for name in xhci_bootstrap ps2_kbd ps2_mouse sched_eevdf xhci; do
    cp "$build/drivers/$name.mod" "$scratch/modules/$name.mod"
done
nm=/nix/store/3zv0slhf2ppzi3c26152d14mac395ga4-binutils-2.46/bin/nm
KSYMTAB="$root/src/kernel/src/ksymtab.cpp" NM_BIN="$nm" python3 scripts/check_module_symbols.py "$scratch/modules"
"$nm" -C "$scratch/BROOK.elf" | rg ' [Tt] DellXhci(SkipLegacyHandoff|RecordHandoff)$'
for name in E2FSCK FATFSCK PANICLOG HWUPSYS; do
    mcopy -i "$source_image" "::/BOOT/$name.ELF" "$scratch/imports/$name.ELF"
done
mcopy -i "$source_image" ::/BOOT/BIN/BUSYBOX "$scratch/imports/BUSYBOX"

args=(--busybox "$scratch/imports/BUSYBOX"
      --component "BOOT/E2FSCK.ELF=$scratch/imports/E2FSCK.ELF"
      --component "BOOT/FATFSCK.ELF=$scratch/imports/FATFSCK.ELF"
      --component "BOOT/PANICLOG.ELF=$scratch/imports/PANICLOG.ELF"
      --component "BOOT/HWUPSYS.ELF=$scratch/imports/HWUPSYS.ELF"
      --component "DRIVERS/XHCI.MOD=$scratch/modules/xhci_bootstrap.mod"
      --component "DRIVERS/PS2_KBD.MOD=$scratch/modules/ps2_kbd.mod"
      --component "DRIVERS/PS2_MOUSE.MOD=$scratch/modules/ps2_mouse.mod"
      --component "DRIVERS/SCHED_EEVDF.MOD=$scratch/modules/sched_eevdf.mod"
      --component "DRIVERS/XHCIDIAG.MOD=$scratch/modules/xhci.mod")
builder_script="$builder/scripts/build_dell_generic_initrd.py"
python3 "$builder_script" --output "$scratch/normal/INITRD.IMG" --dell-diagnostic "${args[@]}" > "$scratch/normal/RECEIPT.json"
python3 "$builder_script" --output "$scratch/skip/INITRD.IMG" --xhci-skip-legacy-handoff "${args[@]}" > "$scratch/skip/RECEIPT.json"
rm -r "$scratch/imports"
python3 "$proof/check-matched-dell-initrds.py" "$scratch" "$builder" "$device_tip" "$builder_tip" "$source_image"
(cd "$scratch" && sha256sum BROOK.elf MODULES.json modules/*.mod normal/* skip/* > SHA256SUMS && sha256sum -c SHA256SUMS)
mv --no-clobber -T "$scratch" "$output"
test ! -d "$scratch"
printf 'Matched unsigned diagnostic inputs only: %s\n' "$output"
