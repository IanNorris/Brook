#!/usr/bin/env bash
#
# rust_merge_queue.sh <branch> <task-id> -- the only way a task branch merges
# into rust/integration. See docs/brook/rust-gate.md.
#
# One request at a time, serialized on the merge lock, which is held from the
# first git operation to mark-merged, so a merge can never invalidate a gate
# that is already running. Steps, in order:
#   1. refuse while an earlier mark-merged failure has halted merging
#   2. refuse dirty trees and commits not authored and committed as Brook Agent
#   3. rebase the branch onto rust/integration in the warm queue worktree
#      (build/rust-gate-queue) and check the rebased commits' identity again
#   4. scripts/rust_gate.sh (full) on that exact rebased sha
#   5. re-read the task in the port DB: still the caller's, in progress or in
#      review, an APPROVE receipt at the branch tip, and an M(n+1) task only
#      once tag rust-mN exists
#   6. portdb gate-check on the candidate, immediately before the fast-forward
#   7. git merge --ff-only of the tested sha
#   8. portdb unsafe mark-merged; on failure alert and halt further merges
#   9. move the branch to the merged sha (the author's worktree too, when it is clean)
#
# Environment: PORTDB_AGENT (required: the task's owner), PORTDB_PATH (scratch
# DB for controls), PORTDB_TOOL, GATE_INTEG_WORKTREE, GATE_QUEUE_WORKTREE,
# GATE_LOG_DIR, GATE_MERGE_LOCK, GATE_HALT_FILE, GATE_PENDING_FILE,
# GATE_RUST_GATE_CMD (the gate; controls use a stub), GATE_MC_BIN, GATE_NO_NIX.
#
# Exit codes: 0 merged, 1 refused or gate failed (nothing merged), 2 usage,
#             3 merged but integration and the unsafe registry disagree (merging halted).

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/rust_gate_lib.sh
source "${SCRIPT_DIR}/rust_gate_lib.sh"

BRANCH="${1:-}"
TASK_ID="${2:-}"
if [ -z "${BRANCH}" ] || [ -z "${TASK_ID}" ] || [ "$#" -ne 2 ]; then
    echo "usage: $0 <branch> <task-id>" >&2
    exit 2
fi
if [ -z "${PORTDB_AGENT:-}" ]; then
    echo "FAIL: set PORTDB_AGENT to the agent that owns task ${TASK_ID}" >&2
    exit 2
fi

# The gate and portdb need the dev shell; one shell for the whole request.
if [ -z "${IN_NIX_SHELL:-}" ] && [ -z "${GATE_NO_NIX:-}" ]; then
    exec nix-shell "${SCRIPT_DIR}/../shell.nix" --run "$(printf '%q ' "$0" "$@")"
fi
gate_export_environment

# --- 1. Halt files ---
gate_refuse_if_halted
gate_take_merge_lock
gate_start_run_log "task${TASK_ID}"
echo "merge queue run ${RUN_ID}: branch=${BRANCH} task=#${TASK_ID} agent=${PORTDB_AGENT}"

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
gate_init_submodules

# --- 4. The full gate on the exact candidate ---
gate_run_full "${CANDIDATE_SHA}" "${BASE_SHA}"

# --- 5. Re-read the task under the lock ---
gate_step "re-reading task #${TASK_ID}"
TASK_JSON="$(portdb --json task show "${TASK_ID}" 9>&-)" || gate_fail "cannot read task #${TASK_ID}"
NEEDS_RECEIPT=0
[ "${CANDIDATE_SHA}" = "${BASE_SHA}" ] || NEEDS_RECEIPT=1
TASK_CHECK="$(printf '%s' "${TASK_JSON}" | python3 -c '
import json, re, sys
agent, tip, needs_receipt = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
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
        if reviewer == agent or (vendor(reviewer) == vendor(agent) and not fable_review):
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
        print("no other-vendor APPROVE review receipt for task #%s at the branch tip %s" % (task["id"], tip[:12])); sys.exit(1)
milestone = (task.get("milestone") or "M0").upper()
m = re.fullmatch(r"M(\d+)", milestone)
if not m:
    print("task #%s has an unreadable milestone %r" % (task["id"], milestone)); sys.exit(1)
if int(m.group(1)) > 0:
    print("rust-m%d" % (int(m.group(1)) - 1)); sys.exit(2)  # needs the previous milestone tag
' "${PORTDB_AGENT}" "${BRANCH_TIP}" "${NEEDS_RECEIPT}")"
case "$?" in
    0) ;;
    2) git -C "${INTEG}" rev-parse --verify -q "refs/tags/${TASK_CHECK}" >/dev/null \
           || gate_fail "task #${TASK_ID} belongs to a later milestone and tag ${TASK_CHECK} does not exist yet" ;;
    *) gate_fail "${TASK_CHECK}" ;;
esac

# --- 6-8. gate-check, fast-forward, mark-merged ---
gate_check_merge_and_mark "${CANDIDATE_SHA}" "${BASE_SHA}" "task #${TASK_ID} ${BRANCH}" "${TASK_ID}"

# --- 9. Move the branch to what merged ---
gate_step "moving ${BRANCH} to the merged sha"
if [ -n "${BRANCH_WORKTREE}" ] && gate_is_clean "${BRANCH_WORKTREE}" \
   && [ "$(git -C "${BRANCH_WORKTREE}" rev-parse HEAD)" = "${BRANCH_TIP}" ]; then
    # reset --keep never discards local changes; the tree was clean a moment ago.
    git -C "${BRANCH_WORKTREE}" reset -q --keep "${CANDIDATE_SHA}" 9>&- \
        || echo "(could not move ${BRANCH_WORKTREE} to ${CANDIDATE_SHA}; the merge stands)" >&2
elif [ -z "${BRANCH_WORKTREE}" ]; then
    git -C "${INTEG}" update-ref "refs/heads/${BRANCH}" "${CANDIDATE_SHA}" "${BRANCH_TIP}" 9>&- \
        || echo "(${BRANCH} moved during the gate; left as is, the merge stands)" >&2
else
    echo "(${BRANCH_WORKTREE} changed during the gate; ${BRANCH} left at its own tip, the merge stands)" >&2
fi

gate_step "summary"
SUMMARY="merge queue ${RUN_ID}: merged ${BRANCH} -> ${INTEG_BRANCH} at ${CANDIDATE_SHA} (from ${BASE_SHA}); run log ${RUN_LOG}"
echo "${SUMMARY}"
portdb note add "${SUMMARY}" --task "${TASK_ID}" 9>&- || true
exit 0
