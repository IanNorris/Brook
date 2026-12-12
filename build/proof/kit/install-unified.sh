#!/usr/bin/env bash
# Runs only in the disposable rescue VM. Same as dc4469ee install-production-successor.sh, but the
# expected public-pin digest comes from the tools image (fixture or production variant).
set -euo pipefail
top=/mnt/brook-tools
python=/nix/store/zbdai1a2bqyxr6dydmkhkm6isama4f6s-python3-3.13.12-env/bin
tools=/nix/store/jjxngswsb214vb58qx485jhmilf0kxxy-coreutils-9.10/bin:/nix/store/9hijpaxhpc451k8s3wdi8x6kwznwfdys-dosfstools-4.2/bin:/nix/store/775pg3fj605iqgc5wz54g9f11wikrq7f-e2fsprogs-1.47.3-bin/bin:/nix/store/5msrvv9zb6d25m8gz961arfyp4mxvcb5-mtools-4.0.49/bin:/nix/store/m32bd1hka5jszdkrr0851954wrl0vm72-rsync-3.4.1/bin:/nix/store/9rpism89x6lyjcwzzkp6kana25rs03nn-systemd-260.1/bin:/nix/store/g9h37kjrpvyzhsq4a79v2qkrpl4y1s7k-util-linux-2.42-bin/bin
export PATH="$python:$tools:$PATH"
export BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
export PYTHONDONTWRITEBYTECODE=1

need() {
    local detail=$1
    shift
    if ! "$@"; then
        printf 'Brook installer stopped: %s\n' "$detail" >&2
        exit 1
    fi
}

need 'expected target and layout arguments' test "$#" -eq 2
need 'owner witness requires the production layout' test "$2" = production
need 'disposable target is not a block device in the rescue guest' test -b "$1"
need 'disposable target serial differs' test "$(lsblk -dn -o SERIAL "$1")" = BROOK-INSTALL-QA
need 'disposable target size differs' test "$(blockdev --getsize64 "$1")" -eq 8589934592
need 'production public pin is not 32 bytes' test "$(wc -c < "$top/production-release.pub")" -eq 32
printf "%s  %s\n" "$(cat "$top/release-public.sha256")" \
    "$top/production-release.pub" | sha256sum -c -
scratch=$(mktemp -d /tmp/brook-production-installer.XXXXXX)
trap 'rm -rf -- "$scratch"' EXIT
cp -a "$top/scripts" "$top/tools" "$scratch/"
need 'pinned release verifier is missing or lacks execute permission' \
    test -x "$scratch/scripts/verify_dell_install_release.py"
printf '%s  %s\n' 1959e830c4f4636c80cea085dd4b76a89701b2c064e1c77f91ea66962a7a3944 \
    "$scratch/scripts/update-elf-check" | sha256sum -c -
"$python/python3" -u "$scratch/scripts/install_dell_linux.py" --target "$1" --esp-size "$2" --remote-debugging off \
    --release /mnt/release/release --trusted-verifier "$scratch/scripts/verify_dell_install_release.py" \
    --pinned-public-key "$top/production-release.pub"
