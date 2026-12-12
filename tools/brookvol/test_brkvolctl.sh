#!/usr/bin/env bash
# ctest: brkvolctl round trip (format with payload, inspect, passphrase and
# recovery unlock, add/remove slots, rekey with full re-encryption, decrypt).
set -euo pipefail
tool=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
cd "$dir"
head -c 3000000 /dev/urandom > plain
export BROOKVOL_PASSPHRASE=first-pass
expect_bad_geometry() {
    local error=$1
    shift
    if "$tool" format rejected.img --size-mib 1 --argon 8192,1,1 "$@" > /dev/null 2> bad-geometry.txt; then
        echo "format accepted invalid geometry: $*" >&2
        exit 1
    fi
    grep -Fq -- "$error" bad-geometry.txt
    test ! -e rejected.img
}
expect_bad_geometry "invalid --offset" --offset -1
expect_bad_geometry "invalid --offset" --offset 18446744073709551616
expect_bad_geometry "invalid --offset" --offset 1garbage
expect_bad_geometry "invalid --size-mib" --size-mib 17592186044417
expect_bad_geometry "invalid --data-offset-kib" --data-offset-kib 18014398509482112
expect_bad_geometry "image extent exceeds the host offset limit" --offset 0x7fffffffffffffff

off=0x100000
"$tool" format v.img --offset $off --size-mib 4 --data-offset-kib 128 --argon 8192,1,1 --ext2 plain > fmt.txt
rec=$(tail -1 fmt.txt)
"$tool" inspect v.img --offset $off | grep -q "slot 1: recovery"
"$tool" check v.img --offset $off | grep -q "via slot 0"
BROOKVOL_RECOVERY="$rec" "$tool" check v.img --offset $off --recovery | grep -q "via slot 1"
lower=$(echo "$rec" | tr 'A-Z-' 'a-z ')
BROOKVOL_RECOVERY="$lower" "$tool" check v.img --offset $off --recovery | grep -q "via slot 1"
if BROOKVOL_PASSPHRASE=wrong "$tool" check v.img --offset $off 2>/dev/null; then exit 1; fi
"$tool" decrypt v.img --offset $off --out out1
cmp -n 3000000 plain out1
BROOKVOL_NEW_PASSPHRASE=second-pass "$tool" add-passphrase v.img --offset $off --argon 8192,1,1 | grep -q "slot 2"
BROOKVOL_PASSPHRASE=second-pass "$tool" check v.img --offset $off | grep -q "via slot 2"
"$tool" remove-slot v.img --offset $off --slot 1 >/dev/null
if BROOKVOL_RECOVERY="$rec" "$tool" check v.img --offset $off --recovery 2>/dev/null; then exit 1; fi
# Keep a stale header image: removal alone is not revocation (spec A4).
dd if=v.img of=stale.hdr bs=1024 skip=1024 count=128 status=none
BROOKVOL_NEW_PASSPHRASE=third-pass "$tool" rekey v.img --offset $off --argon 8192,1,1 > rekey.txt
BROOKVOL_PASSPHRASE=third-pass "$tool" decrypt v.img --offset $off --out out2
cmp -n 3000000 plain out2
if BROOKVOL_PASSPHRASE=second-pass "$tool" check v.img --offset $off 2>/dev/null; then exit 1; fi
# The stale header still opens with the old passphrase, but its VMK no longer
# decrypts the re-encrypted data: restore it and compare.
cp v.img rolled.img
dd if=stale.hdr of=rolled.img bs=1024 seek=1024 conv=notrunc status=none
BROOKVOL_PASSPHRASE=first-pass "$tool" decrypt rolled.img --offset $off --out out3
if cmp -s -n 3000000 plain out3; then echo "stale header still decrypts after rekey"; exit 1; fi
BROOKVOL_RECOVERY="$(tail -1 rekey.txt)" "$tool" check v.img --offset $off --recovery | grep -q "via slot 1"
echo "test_brkvolctl: PASS"
