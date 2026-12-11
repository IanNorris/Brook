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
off=1048576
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
