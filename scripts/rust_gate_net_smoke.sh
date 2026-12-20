#!/usr/bin/env bash
# Select and isolate the gate's Nix disk before starting the networking smoke.
# Called under the gate's QEMU lock. The source is a disposable test fixture
# provisioned out of band; run-qemu.sh must never update or write that source.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_DISK="$1"
shift
SOURCE_DISK="${BROOK_NIX_DISK:-${DEFAULT_DISK}}"

fail() {
    echo "smoke-net fixture: $*" >&2
    echo "Provision a disposable NIXSTORE image with /nix/bin/curl and its store closure," >&2
    echo "then place it at ${DEFAULT_DISK} or set BROOK_NIX_DISK to its path." >&2
    exit 1
}

[ -f "${SOURCE_DISK}" ] || fail "image missing or not a regular file: ${SOURCE_DISK}"
command -v debugfs >/dev/null || fail "debugfs is required (use the Brook dev shell)"
# debugfs can return zero even if the requested path is missing.
CURL_STAT="$(debugfs -R 'stat /bin/curl' "${SOURCE_DISK}" 2>/dev/null)" || fail "cannot inspect ${SOURCE_DISK}"
if [[ ! "${CURL_STAT}" =~ Type:[[:space:]]+regular[[:space:]]+Mode:[[:space:]]+([0-7]+) ]]; then
    fail "${SOURCE_DISK} lacks a regular /nix/bin/curl"
fi
CURL_MODE="${BASH_REMATCH[1]}"
(( (8#${CURL_MODE} & 0111) != 0 )) || fail "${SOURCE_DISK}: /nix/bin/curl is not executable"
[[ "${CURL_STAT}" =~ Size:[[:space:]]+[1-9][0-9]*([[:space:]]|$) ]] || fail "${SOURCE_DISK}: /nix/bin/curl is empty"

# QEMU opens its Nix drive writable and can change filesystem metadata.
# Use a fresh copy so retries and other workers get the same starting state.
SCRATCH="$(mktemp -d /tmp/brook-smoke-net-XXXXXX)"
trap 'rm -rf -- "${SCRATCH}"' EXIT
DISK="${SCRATCH}/nix.img"
cp --reflink=auto --sparse=always -- "${SOURCE_DISK}" "${DISK}"
chmod u+w "${DISK}"
echo "smoke-net fixture: ${SOURCE_DISK} (private copy)"
BROOK_NIX_DISK="${DISK}" "${SCRIPT_DIR}/smoke-test.sh" "$@"
