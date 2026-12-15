#!/usr/bin/env bash
# Regenerates the C interface header for the Rust kernel crate and compares it with the checked-in copy.
#   scripts/check_rust_interface_header.sh            fail if src/rust_interface/generated/brook_rust.h is stale
#   scripts/check_rust_interface_header.sh --update   rewrite it
# Run inside nix-shell (it supplies cbindgen). Offline, locked, stable Rust only.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUST_DIR="${ROOT_DIR}/rust"
HEADER="${ROOT_DIR}/src/rust_interface/generated/brook_rust.h"

if ! command -v cbindgen >/dev/null 2>&1; then
    echo "check_rust_interface_header: cbindgen not found; run inside nix-shell" >&2
    exit 2
fi

generated="$(mktemp)"
difference="$(mktemp)"
trap 'rm -f "${generated}" "${difference}"' EXIT

(cd "${RUST_DIR}" && CARGO_NET_OFFLINE=true cbindgen --config kernel/cbindgen.toml \
    --crate brook_kernel --lockfile Cargo.lock --quiet --output "${generated}")

if [[ "${1:-}" == "--update" ]]; then
    mkdir -p "$(dirname "${HEADER}")"
    cp "${generated}" "${HEADER}"
    echo "updated ${HEADER#"${ROOT_DIR}/"}"
    exit 0
fi

if [[ ! -f "${HEADER}" ]] || ! diff -u "${HEADER}" "${generated}" >"${difference}" 2>&1; then
    echo "error: src/rust_interface/generated/brook_rust.h is out of date with the Rust exports." >&2
    head -40 "${difference}" >&2
    echo "Regenerate it: scripts/check_rust_interface_header.sh --update   (then commit the result)" >&2
    exit 1
fi
echo "brook_rust.h is up to date."
