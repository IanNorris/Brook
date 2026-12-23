#!/usr/bin/env bash
#
# rust_merge_queue.sh <branch> <task-id> [<task-id>...] -- the only way a task
# branch merges into rust/integration. Several ids merge tasks that share one
# branch; each is re-read and checked. Run it from the integration worktree
# (build/rust-integ/scripts); it refuses any other copy. See docs/brook/rust-gate.md.
#
# One request at a time, serialized on the merge lock, which is held from the
# first git operation to mark-merged, so a merge can never invalidate a gate
# that is already running. Steps, in order:
#   1. refuse while an earlier mark-merged failure has halted merging
#   2. refuse dirty trees, commits not authored and committed as Brook Agent,
#      and commits without a "Port-Task: #<task>" trailer
#   3. rebase the branch onto rust/integration in the warm queue worktree
#      (build/rust-gate-queue) and check the rebased commits' identity again
#   4. re-read the task in the port DB before the gate (4a) and again after it (5):
#      still the caller's, in progress or in review, and an M(n+1) task only once
#      tag rust-mN exists. An APPROVE receipt at the branch tip is needed for tiers
#      hard, design and coordinator, for any change touching a path in
#      scripts/rust_review_paths.list, and for any change inside a parity test
#      that declares deviations (scripts/check_parity_deviations.py, #118);
#      other changes merge on the gate alone and go to the bulk-review ledger.
#      The receipt check accepts claude-opus-review for every Claude author
#      (DECISIONS-rust.md, 22-23 Dec)
#   4b. scripts/rust_gate.sh (full) on that exact rebased sha
#   5. the same re-read, after the gate, because a task can change while it runs
#   6. portdb gate-check on the candidate, immediately before the fast-forward
#   7. git merge --ff-only of the tested sha
#   8. portdb unsafe mark-merged; on failure alert and halt further merges
#   9. print the new integration sha; the author rebases (branches and worktrees are never moved)
#
# Environment: PORTDB_AGENT (required: the task's owner), PORTDB_PATH (scratch
# DB for controls), PORTDB_TOOL, GATE_INTEG_WORKTREE, GATE_QUEUE_WORKTREE,
# GATE_LOG_DIR, GATE_MERGE_LOCK, GATE_HALT_FILE, GATE_PENDING_FILE,
# GATE_RUST_GATE_CMD (the gate; controls use a stub), GATE_MC_BIN, GATE_NO_NIX,
# GATE_QUEUE_STATE_DIR (the queue's own step cache, default build/rust-gate-queue-state),
# GATE_REVIEW_PATHS (the review path list), GATE_REVIEW_LEDGER (the bulk-review ledger),
# GATE_ALLOW_ANY_SCRIPT_COPY=1 (controls only: run a copy outside the integration worktree).
#
# Exit codes: 0 merged, 1 refused or gate failed (nothing merged), 2 usage,
#             3 merged but integration and the unsafe registry disagree (merging halted).

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/rust_gate_lib.sh
source "${SCRIPT_DIR}/rust_gate_lib.sh"

BRANCH="${1:-}"
# One branch may carry several tasks merged together (e.g. a port and its split).
# The first is the primary: it names the run and owns any blocker.
TASK_IDS=("${@:2}")
TASK_ID="${TASK_IDS[0]:-}"
if [ -z "${BRANCH}" ] || [ "${#TASK_IDS[@]}" -eq 0 ]; then
    echo "usage: $0 <branch> <task-id> [<task-id>...]" >&2
    exit 2
fi
for task in "${TASK_IDS[@]}"; do
    [[ "${task}" =~ ^[0-9]+$ ]] || { echo "usage: task ids are numbers, not '${task}'" >&2; exit 2; }
done
TASK_LIST="$(printf '#%s, ' "${TASK_IDS[@]}")"
TASK_LIST="${TASK_LIST%, }"
if [ -z "${PORTDB_AGENT:-}" ]; then
    echo "FAIL: set PORTDB_AGENT to the agent that owns task ${TASK_ID}" >&2
    exit 2
fi

# The gate and portdb need the dev shell; one shell for the whole request.
if [ -z "${IN_NIX_SHELL:-}" ] && [ -z "${GATE_NO_NIX:-}" ]; then
    exec nix-shell "${SCRIPT_DIR}/../shell.nix" --run "$(printf '%q ' "$0" "$@")"
fi
gate_export_environment
gate_require_integration_copy

# --- 1. Halt files ---
gate_refuse_if_halted
gate_take_merge_lock
gate_start_run_log "task${TASK_ID}"
echo "merge queue run ${RUN_ID}: branch=${BRANCH} tasks=${TASK_LIST} agent=${PORTDB_AGENT}"

# --- 2. Trees and identity ---
gate_step "checking trees and identity"
gate_require_integration
git -C "${INTEG}" rev-parse --verify -q "refs/heads/${BRANCH}" >/dev/null || gate_fail "branch ${BRANCH} does not exist"
BRANCH_TIP="$(git -C "${INTEG}" rev-parse "refs/heads/${BRANCH}")"
BASE_SHA="$(git -C "${INTEG}" rev-parse "${INTEG_BRANCH}")"
gate_require_identity "${INTEG}" "branch ${BRANCH}" "${BASE_SHA}..${BRANCH_TIP}"
BRANCH_WORKTREE="$(git -C "${INTEG}" worktree list --porcelain | awk -v b="refs/heads/${BRANCH}" '
    /^worktree /{w=substr($0,10)} /^branch /{ if ($2==b) print w }')"
if [ -n "${BRANCH_WORKTREE}" ]; then
    gate_note_stray_disk "${BRANCH_WORKTREE}"
    gate_is_clean "${BRANCH_WORKTREE}" || gate_fail "branch worktree ${BRANCH_WORKTREE} has uncommitted changes (commit them first)"
fi
gate_prepare_queue_worktree

# --- 3. Rebase in the queue worktree, never in anyone's worktree ---
gate_step "rebasing ${BRANCH} at ${BRANCH_TIP} onto ${BASE_SHA} in ${QUEUE}"
# Both ends are exact shas captured under the lock: a branch that moves now
# cannot change what is tested or reviewed.
git -C "${QUEUE}" checkout -q --detach "${BRANCH_TIP}" 9>&- || gate_fail "cannot check out ${BRANCH_TIP} in ${QUEUE}"
if ! git -C "${QUEUE}" rebase "${BASE_SHA}" 9>&-; then
    git -C "${QUEUE}" rebase --abort 2>/dev/null 9>&-
    git -C "${QUEUE}" checkout -q --detach "${BASE_SHA}" 2>/dev/null 9>&-
    gate_fail "rebase onto ${INTEG_BRANCH} conflicts; the author must rebase, resolve and ask for a resolution check"
fi
CANDIDATE_SHA="$(git -C "${QUEUE}" rev-parse HEAD)"
echo "candidate sha: ${CANDIDATE_SHA}"
gate_require_identity "${QUEUE}" "the rebased candidate" "${BASE_SHA}..${CANDIDATE_SHA}"
gate_require_port_task "${QUEUE}" "${BASE_SHA}..${CANDIDATE_SHA}" "${TASK_IDS[@]}"
gate_init_submodules

# --- 4. Receipts and task state, checked before AND after the gate ---
# The check runs before the gate so a task with no receipt never costs a gate run. It
# runs again after the gate because the task can change while the gate runs.
# gate_fail inside $(...) only ends the subshell, so an unreadable list must stop us here.
SENSITIVE_PATHS="$(gate_sensitive_paths "${BASE_SHA}" "${CANDIDATE_SHA}")" || exit 1
DEVIATION_PATHS="$(gate_deviation_paths "${BASE_SHA}" "${CANDIDATE_SHA}")" || exit 1
declare -A TASK_TIER_OF TASK_NEEDS_RECEIPT_OF
recheck_task() {
local TASK_ID="$1" TASK_JSON TASK_TIER RECEIPT_REASON NEEDS_RECEIPT TASK_CHECK
gate_step "re-reading task #${TASK_ID}"
TASK_JSON="$(portdb --json task show "${TASK_ID}" 9>&-)" || gate_fail "cannot read task #${TASK_ID}"
TASK_TIER="$(printf '%s' "${TASK_JSON}" | python3 -c 'import json, sys; print(json.load(sys.stdin).get("tier") or "")')"
RECEIPT_REASON="$(gate_receipt_reason "${TASK_TIER}" "${SENSITIVE_PATHS}" "${DEVIATION_PATHS}")"
NEEDS_RECEIPT=0
if [ "${CANDIDATE_SHA}" != "${BASE_SHA}" ] && [ -n "${RECEIPT_REASON}" ]; then
    NEEDS_RECEIPT=1
    echo "per-task receipt required: ${RECEIPT_REASON}"
elif [ "${CANDIDATE_SHA}" != "${BASE_SHA}" ]; then
    echo "no per-task receipt required (tier ${TASK_TIER}, no review-list path); merges for bulk review"
fi
TASK_CHECK="$(printf '%s' "${TASK_JSON}" | python3 -c '
import json, re, sys
agent, tip, needs_receipt, reason = sys.argv[1], sys.argv[2], sys.argv[3] == "1", sys.argv[4]
task = json.load(sys.stdin)
if task.get("status") not in ("in_progress", "review"):
    print("task #%s is %r, not in_progress or review (requeued or finished while queued?)" % (task["id"], task.get("status"))); sys.exit(1)
if task.get("owner") != agent:
    print("task #%s is owned by %r, not %r" % (task["id"], task.get("owner"), agent)); sys.exit(1)
if needs_receipt:
    vendor = lambda name: (name or "").split("-")[0]
    line_re = re.compile(r"^review-receipt: #(\d+) author=(\S+) reviewer=(\S+) verdict=([A-Z_]+) sha=([0-9a-f]{7,40})(?:[.\s].*)?$")
    latest = {}  # reviewer (the real note author) -> (note id, verdict)
    for note in task.get("notes", []):
        if note.get("task_id") != task["id"]:
            continue
        reviewer = note.get("author")
        # Cross-vendor review, except that Fable may review other Claude authors: Ian, 15 Dec 10:45Z,
        # while Codex is on fps-only work for quota.
        fable_review = reviewer == "claude-fable" and agent != "claude-fable"
        # Opus reviews Haiku-authored work: Ian, 17 Dec, for quota. Fable stays the sole unsafe approver.
        # Ian, 22-23 Dec (DECISIONS-rust.md, "22-23 Dec 2026: Opus reviews"): claude-opus-review reviews
        # every Claude author, not only Haiku. Only that exact reviewer is added for the other Claude
        # authors; a receipt from the author itself is still refused by the reviewer == agent test.
        opus_review = (agent.startswith("claude-haiku-") and (
            reviewer == "claude-coordinator" or reviewer.startswith("claude-opus"))) or (
            agent.startswith("claude-") and reviewer == "claude-opus-review")
        if reviewer == agent or (vendor(reviewer) == vendor(agent) and not (fable_review or opus_review)):
            continue
        for line in (note.get("body") or "").splitlines():
            m = line_re.match(line.strip())
            if not m or int(m.group(1)) != task["id"] or m.group(2) != agent or m.group(3) != reviewer:
                continue
            if not tip.startswith(m.group(5)):
                continue  # a receipt for another sha says nothing about this tip
            if reviewer not in latest or note["id"] > latest[reviewer][0]:
                latest[reviewer] = (note["id"], m.group(4))
    verdicts = [verdict for _, verdict in latest.values()]
    if any(verdict != "APPROVE" for verdict in verdicts):
        print("a latest reviewer receipt for task #%s at %s is not APPROVE" % (task["id"], tip[:12])); sys.exit(1)
    if not verdicts:
        print("no other-vendor APPROVE review receipt for task #%s at the branch tip %s (needed: %s)" % (task["id"], tip[:12], reason)); sys.exit(1)
milestone = (task.get("milestone") or "M0").upper()
m = re.fullmatch(r"M(\d+)", milestone)
if not m:
    print("task #%s has an unreadable milestone %r" % (task["id"], milestone)); sys.exit(1)
if int(m.group(1)) > 0:
    print("rust-m%d" % (int(m.group(1)) - 1)); sys.exit(2)  # needs the previous milestone tag
' "${PORTDB_AGENT}" "${BRANCH_TIP}" "${NEEDS_RECEIPT}" "${RECEIPT_REASON}")"
case "$?" in
    0) ;;
    2) git -C "${INTEG}" rev-parse --verify -q "refs/tags/${TASK_CHECK}" >/dev/null \
           || gate_fail "task #${TASK_ID} belongs to a later milestone and tag ${TASK_CHECK} does not exist yet" ;;
    *) gate_fail "${TASK_CHECK}" ;;
esac
TASK_TIER_OF["${TASK_ID}"]="${TASK_TIER}"
TASK_NEEDS_RECEIPT_OF["${TASK_ID}"]="${NEEDS_RECEIPT}"
}
# Before the gate: the tip's receipts and the task's state, so a refusal costs no gate run.
for task in "${TASK_IDS[@]}"; do recheck_task "${task}"; done

# --- 4b. The full gate on the exact candidate ---
gate_run_full "${CANDIDATE_SHA}" "${BASE_SHA}"

# --- 5. After the gate: the task may have changed while it ran, so check again ---
for task in "${TASK_IDS[@]}"; do recheck_task "${task}"; done

# --- 6-8. gate-check, fast-forward, mark-merged ---
gate_check_merge_and_mark "${CANDIDATE_SHA}" "${BASE_SHA}" "tasks ${TASK_LIST} ${BRANCH}" "${TASK_ID}"

gate_report_flaky_tests "${CANDIDATE_SHA}" "${TASK_ID}"
for task in "${TASK_IDS[@]}"; do
    if [ "${CANDIDATE_SHA}" != "${BASE_SHA}" ] && [ "${TASK_NEEDS_RECEIPT_OF[${task}]}" -eq 0 ]; then
        gate_record_bulk_review "${task}" "${TASK_TIER_OF[${task}]}" "${BASE_SHA}" "${CANDIDATE_SHA}"
    fi
done

# --- 9. Tell the author; never move their branch or worktree ---
# Agents share worktrees, so a silent move would surprise whoever is in one.
gate_step "the author rebases"
echo "${INTEG_BRANCH} is now ${CANDIDATE_SHA}; rebase ${BRANCH} onto it (its own tip ${BRANCH_TIP:0:12} is left as is)"

gate_step "summary"
SUMMARY="merge queue ${RUN_ID}: merged ${BRANCH} -> ${INTEG_BRANCH} at ${CANDIDATE_SHA} (from ${BASE_SHA}); run log ${RUN_LOG}"
echo "${SUMMARY}"
for task in "${TASK_IDS[@]}"; do portdb note add "${SUMMARY}" --task "${task}" 9>&- || true; done
exit 0
