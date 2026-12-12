#!/usr/bin/env bash
# Runs only in the disposable rescue guest (owner-rescue.sh pattern from d7880da5).
set -euo pipefail
tools=/nix/store/jjxngswsb214vb58qx485jhmilf0kxxy-coreutils-9.10/bin:/nix/store/9hijpaxhpc451k8s3wdi8x6kwznwfdys-dosfstools-4.2/bin:/nix/store/775pg3fj605iqgc5wz54g9f11wikrq7f-e2fsprogs-1.47.3-bin/bin:/nix/store/5msrvv9zb6d25m8gz961arfyp4mxvcb5-mtools-4.0.49/bin:/nix/store/g9h37kjrpvyzhsq4a79v2qkrpl4y1s7k-util-linux-2.42-bin/bin
export PATH="$tools:$PATH"
export BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
export PYTHONDONTWRITEBYTECODE=1
python=/nix/store/zbdai1a2bqyxr6dydmkhkm6isama4f6s-python3-3.13.12-env/bin/python3
input=/mnt/dell-desktop-input
output=/mnt/dell-desktop-output
exchange=/mnt/dell-production-exchange
disk=/dev/disk/by-id/virtio-BROOKREL-QA
exchange_disk=/dev/disk/by-id/virtio-BROOKSIG-QA
private=$(mktemp -d /tmp/brook-unified-release.XXXXXX)
trap 'umount "$output" "$exchange" 2>/dev/null || :; rm -rf -- "$private"' EXIT
mkdir "$output" "$exchange"
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
mount -t ext2 -o nodev,nosuid,noexec "$disk" "$output"
mount -t ext2 -o nodev,nosuid,noexec "$exchange_disk" "$exchange"
checker_sha=1959e830c4f4636c80cea085dd4b76a89701b2c064e1c77f91ea66962a7a3944
printf '%s  %s\n' "$checker_sha" "$input/update-elf-check" | sha256sum -c -
install -m 0700 "$input/update-elf-check" "$private/update-elf-check"
printf '%s  %s\n' "$checker_sha" "$private/update-elf-check" | sha256sum -c -
phase=$(cat "$input/PHASE")
if [[ "$phase" == finalize ]]; then
    for label in A B RECOVERY; do
        install -m 0600 "$input/$label.sig" "$exchange/pairs/$label.sig"
    done
fi
export PYTHONPATH="$input/scripts"
"$python" "$input/unified-release.py" "$phase" \
    --release "$output/release" --exchange "$exchange/pairs" --kit "$input/kit" --plan "$input/PLAN.json" \
    --efi "$input/release.efi" --public "$input/release.pub" --base-public "$input/base-fixture.pub" \
    --capsule-signature "$input/INITRD.sig" --elf-validator "$private/update-elf-check"
sync
umount "$output" "$exchange"
for device in "$disk" "$exchange_disk"; do
    e2fsck -fn "$device" >"$private/fsck.log" 2>&1 || { cat "$private/fsck.log"; exit 1; }
    cat "$private/fsck.log"
    if grep -Eqi 'fix\?|would fix|wrong|corrupt|UNEXPECTED|filesystem still has errors' "$private/fsck.log"; then
        exit 1
    fi
done
printf 'BROOK_PRODUCTION_FSCK_%s\n' PASS
printf 'BROOK_DESKTOP_RELEASE_%s\n' PASS
