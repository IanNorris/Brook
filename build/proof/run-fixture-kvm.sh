#!/usr/bin/env bash
# Fixture-key KVM verdicts for the unified Dell candidate: preflight, install, normal, Recovery, fsck.
# Each arm takes /tmp/brook-qemu.lock itself (4 GiB, NIC-free, headless KVM guest).
set -euo pipefail
top=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
attempt=${1:?attempt suffix}
export BROOK_UNIFIED_VARIANT=fixture PYTHONDONTWRITEBYTECODE=1
export BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
unset WAYLAND_DISPLAY DISPLAY
py=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
accept="$top/kit/unified-accept.py"
r="$top/variant-fixture/media/RELEASE-MEDIA.json"
k="$top/kvm"
mkdir -p "$k"
i="$k/dell-prod-kvm-install-$attempt"; n="$k/dell-prod-kvm-normal-$attempt"
c="$k/dell-prod-kvm-recovery-$attempt"; f="$k/dell-prod-kvm-fsck-$attempt"
echo "== preflight $(date -Is)"; "$py" "$accept" preflight "$r"
echo "== install $(date -Is)"; "$py" "$accept" install "$r" "$i"
echo "== normal $(date -Is)"; "$py" "$accept" normal "$i" "$n"
echo "== recovery $(date -Is)"; "$py" "$accept" recovery "$i" "$n" "$c"
echo "== fsck $(date -Is)"; "$py" "$accept" fsck "$i" "$n" "$c" "$f"
echo "== done $(date -Is)"
cat "$n/verdict.json" "$c/verdict.json" "$f/verdict.json"
