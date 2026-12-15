#!/usr/bin/env bash
# Regenerates the C interface header for the Rust kernel crate and compares it with the checked-in copy.
#   scripts/check_rust_interface_header.sh            fail if src/rust_interface/generated/brook_rust.h is stale
#   scripts/check_rust_interface_header.sh --update   rewrite it
# Run inside nix-shell (it supplies cbindgen). Offline, locked, stable Rust only.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUST_DIR="${ROOT_DIR}/rust"
HEADER="${ROOT_DIR}/src/rust_interface/generated/brook_rust.h"

if ! cbindgen_path="$(command -v "${BROOK_CBINDGEN:-cbindgen}")"; then
    echo "check_rust_interface_header: cbindgen not found; run inside nix-shell" >&2
    exit 2
fi
if ! cargo_path="$(command -v "${BROOK_CARGO:-cargo}")"; then
    echo "check_rust_interface_header: cargo not found; run inside nix-shell" >&2
    exit 2
fi

scratch="$(mktemp -d)"
trap 'rm -rf "${scratch}"' EXIT
generated="${scratch}/brook_rust.h"
difference="${scratch}/header.diff"

cmake -DACTION=cbindgen "-DCARGO=${cargo_path}" "-DRUSTC=${cargo_path%/*}/rustc" \
    "-DWORKSPACE=${RUST_DIR}" "-DTARGET_DIRECTORY=${scratch}/cargo-target" \
    "-DCBINDGEN=${cbindgen_path}" "-DGENERATED_HEADER=${generated}" \
    -P "${ROOT_DIR}/cmake/BrookRustCargo.cmake"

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
