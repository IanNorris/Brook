#!/usr/bin/env bash
# Default (keyless, no early network) INITRD for the unified Dell candidate, then the unsigned
# LZ4HC capsule (header, body, signing message). Modules are fresh from the unified kernel build;
# BusyBox, E2FSCK, FATFSCK, PANICLOG and HWUPSYS are carried byte-identical from the signed
# c25d39f1/d7880da5 default INITRD (their sources are unchanged, except HWUPSYS: see README).
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
top=$(dirname "$here")
kernel_build=/data/Programming/Codex/Brook/build/dell-unified-9dec/build/dell-unified-kernel
worktree=/data/Programming/Codex/Brook/build/dell-unified-9dec
old="$here/old-components"
python=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
export BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
export PYTHONDONTWRITEBYTECODE=1
export PYTHONPATH="$top/installer-dc4469ee/scripts"
rm -rf "$here/default.img" "$here/capsule" "$here/modules"
mkdir "$here/modules"
for m in xhci_bootstrap ps2_kbd ps2_mouse sched_eevdf xhci; do
    cp "$kernel_build/drivers/$m.mod" "$here/modules/$m.mod"
done
# Every import of the INITRD modules and the installed full xHCI must resolve against this kernel.
(cd "$worktree" && KSYMTAB="$worktree/src/kernel/src/ksymtab.cpp" \
    NM_BIN=/nix/store/3zv0slhf2ppzi3c26152d14mac395ga4-binutils-2.46/bin/nm \
    "$python" scripts/check_module_symbols.py "$here/modules") \
    > "$here/module-symbols.log" 2>&1 || { cat "$here/module-symbols.log"; exit 1; }
"$python" "$top/installer-dc4469ee/scripts/build_dell_generic_initrd.py" --output "$here/default.img" \
    --busybox "$old/BOOT/BIN/BUSYBOX" \
    --component "BOOT/E2FSCK.ELF=$old/BOOT/E2FSCK.ELF" \
    --component "BOOT/FATFSCK.ELF=$old/BOOT/FATFSCK.ELF" \
    --component "BOOT/PANICLOG.ELF=$old/BOOT/PANICLOG.ELF" \
    --component "BOOT/HWUPSYS.ELF=$old/BOOT/HWUPSYS.ELF" \
    --component "DRIVERS/XHCI.MOD=$here/modules/xhci_bootstrap.mod" \
    --component "DRIVERS/PS2_KBD.MOD=$here/modules/ps2_kbd.mod" \
    --component "DRIVERS/PS2_MOUSE.MOD=$here/modules/ps2_mouse.mod" \
    --component "DRIVERS/SCHED_EEVDF.MOD=$here/modules/sched_eevdf.mod" > "$here/initrd-build.log" 2>&1
"$python" -c 'import sys; from pathlib import Path; from build_dell_generic_initrd import verify_initrd; verify_initrd(Path(sys.argv[1]).read_bytes(), profile="default")' "$here/default.img"
"$python" "$top/kit/prepare-signing.py" capsule "$here/default.img" "$here/capsule"
(cd "$here" && sha256sum default.img capsule/* modules/*) | tee "$here/INITRD.sha256"
