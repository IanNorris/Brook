#!/usr/bin/env bash
#
# rust_mainline_sync.sh <mainline ref> -- the coordinator's merge of the C++
# mainline into rust/integration (a merge commit), daily and before each
# milestone. See docs/brook/rust-gate.md.
#
# Same discipline as scripts/rust_merge_queue.sh, under the same merge lock:
#   1. refuse unless run by claude-coordinator on a commit reachable from the
#      mainline branch; refuse while merging is halted or integration is dirty
#   2. merge <ref> into rust/integration in the warm queue worktree
#      (a conflict stops here: resolve it on a task branch instead)
#   3. scripts/rust_gate.sh --mainline-merge (full) on the merge commit: the
#      Port-Task trailer rule (rust_merge_queue.sh) and the loader-closure/loader-hash rules do not apply to it
#   4. portdb gate-check immediately before the fast-forward
#   5. git merge --ff-only of the tested merge commit
#   6. portdb unsafe mark-merged; on failure alert and halt further merges
#
# Environment: PORTDB_AGENT, which must be claude-coordinator; GATE_MAINLINE_BRANCH
# (default main): <ref> must be reachable from it; and the GATE_* overrides
# listed in rust_merge_queue.sh.
#
# Exit codes: 0 merged (or already up to date), 1 refused or gate failed,
#             2 usage, 3 merged but integration and the unsafe registry disagree.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/rust_gate_lib.sh
source "${SCRIPT_DIR}/rust_gate_lib.sh"

MAINLINE_REF="${1:-}"
if [ -z "${MAINLINE_REF}" ] || [ "$#" -ne 1 ]; then
    echo "usage: $0 <mainline ref>" >&2
    exit 2
fi
if [ "${PORTDB_AGENT:-}" != "${MAINLINE_AGENT}" ]; then
    # Any other agent could pass a task branch as the "mainline ref" and skip review.
    echo "GATE FAIL: only ${MAINLINE_AGENT} runs a mainline sync (PORTDB_AGENT=${PORTDB_AGENT:-unset})" >&2
    exit 1
fi
if [ -z "${IN_NIX_SHELL:-}" ] && [ -z "${GATE_NO_NIX:-}" ]; then
    exec nix-shell "${SCRIPT_DIR}/../shell.nix" --run "$(printf '%q ' "$0" "$@")"
fi
gate_export_environment
gate_require_integration_copy

gate_refuse_if_halted
gate_take_merge_lock
gate_start_run_log "mainline"
echo "mainline sync run ${RUN_ID}: ref=${MAINLINE_REF} agent=${PORTDB_AGENT}"

gate_step "checking trees"
gate_require_integration
MAINLINE_SHA="$(git -C "${INTEG}" rev-parse --verify -q "${MAINLINE_REF}^{commit}")" || gate_fail "unknown ref ${MAINLINE_REF}"
git -C "${INTEG}" merge-base --is-ancestor "${MAINLINE_SHA}" "refs/heads/${MAINLINE_BRANCH}" 9>&- \
    || gate_fail "${MAINLINE_REF} (${MAINLINE_SHA:0:12}) is not on ${MAINLINE_BRANCH}; a mainline sync merges only mainline commits"
BASE_SHA="$(git -C "${INTEG}" rev-parse "${INTEG_BRANCH}")"
if git -C "${INTEG}" merge-base --is-ancestor "${MAINLINE_SHA}" "${BASE_SHA}"; then
    echo "${MAINLINE_REF} (${MAINLINE_SHA}) is already in ${INTEG_BRANCH}; nothing to do"
    exit 0
fi
gate_prepare_queue_worktree

gate_step "merging ${MAINLINE_REF} (${MAINLINE_SHA}) into ${BASE_SHA} in ${QUEUE}"
git -C "${QUEUE}" checkout -q --detach "${BASE_SHA}" 9>&- || gate_fail "cannot check out ${BASE_SHA} in ${QUEUE}"
if ! git -C "${QUEUE}" merge --no-ff --no-edit -m "Mainline sync: merge ${MAINLINE_REF} (${MAINLINE_SHA:0:12}) into ${INTEG_BRANCH}" \
        "${MAINLINE_SHA}" 9>&-; then
    git -C "${QUEUE}" merge --abort 2>/dev/null 9>&-
    gate_fail "merging ${MAINLINE_REF} conflicts; resolve it on a task branch"
fi
CANDIDATE_SHA="$(git -C "${QUEUE}" rev-parse HEAD)"
echo "merge commit: ${CANDIDATE_SHA}"
# Mainline's own commits keep their authors; the merge commit is the flow's.
gate_require_identity "${QUEUE}" "the mainline merge commit" -1 "${CANDIDATE_SHA}"
gate_init_submodules

gate_run_full "${CANDIDATE_SHA}" "${BASE_SHA}" --mainline-merge
gate_check_merge_and_mark "${CANDIDATE_SHA}" "${BASE_SHA}" "mainline sync of ${MAINLINE_REF}" ""
gate_report_flaky_tests "${CANDIDATE_SHA}" ""

SUMMARY="mainline sync ${RUN_ID}: merged ${MAINLINE_REF} (${MAINLINE_SHA}) into ${INTEG_BRANCH} at ${CANDIDATE_SHA}; run log ${RUN_LOG}"
echo "${SUMMARY}"
portdb note add "${SUMMARY}" --to claude-coordinator 9>&- || true
exit 0
