#!/usr/bin/env bash
# Re-record src/tests/test_tpm2_seal/transcript.txt against a fresh, disposable
# swtpm (TPM 2.0, libtpms). Host only; never touches a physical TPM.
#   record.sh BUILD_DIR/test_tpm2_seal
set -euo pipefail
test_bin=$1
here=$(cd "$(dirname "$0")" && pwd)
swtpm_bin=${SWTPM:-$(command -v swtpm || echo /nix/store/s1f5981r0rhfhmh6gn8i81kbksqxr1gg-swtpm-0.10.1/bin/swtpm)}
export PATH="$(dirname "$swtpm_bin"):$PATH"
dir=$(mktemp -d)
trap 'kill $pid 2>/dev/null || true; rm -rf "$dir"' EXIT
mkdir "$dir/state"
swtpm socket --tpm2 --tpmstate dir="$dir/state" \
    --server type=unixio,path="$dir/tpm.sock" --ctrl type=unixio,path="$dir/ctrl.sock" \
    --flags not-need-init --log file="$dir/swtpm.log",level=1 &
pid=$!
for _ in $(seq 50); do [ -S "$dir/tpm.sock" ] && [ -S "$dir/ctrl.sock" ] && break; sleep 0.1; done
"$test_bin" --record "$dir/tpm.sock" "$dir/ctrl.sock" "$here/transcript.txt"
echo "recorded $(grep -c '^C ' "$here/transcript.txt") commands"
