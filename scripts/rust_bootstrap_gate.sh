#!/usr/bin/env bash
#
# Retired by task #32 (m0-gate). Merges go through scripts/rust_merge_queue.sh,
# which runs the full scripts/rust_gate.sh on each rebased candidate in the warm
# queue worktree. This stub forwards old invocations so nothing merges ungated.
echo "rust_bootstrap_gate.sh is retired; forwarding to scripts/rust_merge_queue.sh" >&2
exec "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/rust_merge_queue.sh" "$@"
