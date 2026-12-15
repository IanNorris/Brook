#!/usr/bin/env bash
# Function-coverage gate: every function in brook_shared and the brook_kernel
# category modules needs a host test hit. See scripts/check_rust_coverage.py
# for the counting rules and rust/policy/coverage-exempt.txt for exemptions.
# Re-enters the pinned dev shell when cargo-llvm-cov is not on PATH.
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if ! command -v cargo-llvm-cov >/dev/null 2>&1; then
    unset WAYLAND_DISPLAY DISPLAY
    quoted_arguments=""
    if (($# > 0)); then printf -v quoted_arguments '%q ' "$@"; fi
    exec nix-shell "$repo_root/shell.nix" --run "bash $(printf '%q' "$repo_root/scripts/check_rust_coverage.sh") $quoted_arguments"
fi
exec python3 "$repo_root/scripts/check_rust_coverage.py" --root "$repo_root" "$@"
