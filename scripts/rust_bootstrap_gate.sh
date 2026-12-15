#!/usr/bin/env bash
#
# rust_bootstrap_gate.sh <branch> <task-id> -- the Rust port merge rule that
# applies until m0-gate (scripts/rust_gate.sh + rust_merge_queue.sh) exists.
# See notes/rust-port/PLAN.md section 8. Nothing merges into rust/integration
# without passing through here.
#
# The merge lock is held from the first git operation to the fast-forward and
# the unsafe mark-merged step, so a merge can never invalidate a gate that is
# already running. Steps, in order:
#   1. refuse while an earlier mark-merged failure has halted the gate
#   2. refuse dirty trees (the branch's worktree, integration, scratch)
#   3. refuse low memory
#   4. rebase the branch onto rust/integration in a detached scratch checkout
#   5. Release build, host tests, QEMU boot smoke, loader-closure check
#   6. re-read the task in the port DB (still ours, in progress, milestone ok)
#   7. portdb gate-check on the candidate (ABORT + unsafe registry)
#   8. git merge --ff-only of the tested sha
#   9. portdb unsafe mark-merged; on failure alert and halt further merges
#
# Environment (all optional except the agent name):
#   PORTDB_AGENT          the agent that owns the task (required)
#   PORTDB_PATH           port DB path (use a scratch DB for control tests)
#   GATE_INTEG_WORKTREE   integration worktree, merges only
#   GATE_SCRATCH_WORKTREE detached scratch checkout the gate builds in
#   GATE_MIN_AVAILABLE_GB minimum `free -g` available memory (default 12)
#   GATE_LOG_DIR          where logs and the baseline summary go
#   GATE_STATE_DIR        baseline failure sets (default build/rust-gate)
#   GATE_BUILD_CMD / GATE_HOST_BUILD_CMD / GATE_CTEST_CMD / GATE_CTEST_LIST_CMD / GATE_SMOKE_CMD
#                         override the step commands (control tests only)
#   GATE_MERGE_LOCK       merge lock path (control tests only)
#   GATE_NO_NIX           skip the nix-shell re-exec (control tests only)
#   GATE_MC_BIN           Mission Control CLI used for alerts (default: mc)
#
# Exit codes: 0 merged, 1 gate failed (nothing merged), 2 usage,
#             3 merged but integration/DB disagree (gate halted).

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORTDB_TOOL="${PORTDB_TOOL:-/data/Programming/Brook/notes/rust-port/portdb.py}"
BUILD_ROOT="/data/Programming/Codex/Brook/build"
INTEG_BRANCH="rust/integration"
INTEG="${GATE_INTEG_WORKTREE:-${BUILD_ROOT}/rust-integ}"
SCRATCH="${GATE_SCRATCH_WORKTREE:-${BUILD_ROOT}/rust-gate-scratch}"
MERGE_LOCK="${GATE_MERGE_LOCK:-/tmp/brook-rust-merge.lock}"
BUILD_LOCK="/tmp/brook-build.lock"
QEMU_LOCK="/tmp/brook-qemu.lock"
HALT_FILE="/tmp/brook-rust-gate-halted"
# Written just before the fast-forward and removed only after mark-merged
# succeeds; a leftover means a run died between the two steps.
PENDING_FILE="/tmp/brook-rust-gate-pending"
LOCK_WAIT_SECONDS=7200
AGREED_IDENTITY="Brook Agent <noreply@brook.invalid>"
MIN_AVAILABLE_GB="${GATE_MIN_AVAILABLE_GB:-12}"
LOG_DIR="${GATE_LOG_DIR:-/data/Programming/Brook/notes/rust-port/gate-logs}"
MC_BIN="${GATE_MC_BIN:-mc}"
JOBS=8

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

# The Brook agent identity applies to the rebase's rewritten commits.
export GIT_AUTHOR_NAME="Brook Agent" GIT_COMMITTER_NAME="Brook Agent"
export GIT_AUTHOR_EMAIL="noreply@brook.invalid" GIT_COMMITTER_EMAIL="noreply@brook.invalid"
# sort and comm must agree on one collation (a baseline sorted under another locale falsely reported missing tests).
export LC_ALL=C
# Host tests and QEMU stay headless (no GUI windows on the build host).
unset WAYLAND_DISPLAY DISPLAY
# test_brook_session_env reads XDG_CONFIG_DIRS; clearing it makes baseline and candidate runs like-for-like.
unset XDG_CONFIG_DIRS

# The build and QEMU smoke need the Brook nix-shell (fonts, OVMF, qemu, mtools).
if [ -z "${IN_NIX_SHELL:-}" ] && [ -z "${GATE_NO_NIX:-}" ]; then
    exec nix-shell "${SCRIPT_DIR}/../shell.nix" --run "$(printf '%q ' "$0" "$@")"
fi

portdb() { python3 "${PORTDB_TOOL}" --agent "${PORTDB_AGENT}" "$@"; }
fail() { echo "GATE FAIL: $*" >&2; exit 1; }
step() { echo; echo "==> $*"; }

# --- 1. Halt file: an earlier merge left integration and the DB disagreeing ---
if [ -e "${PENDING_FILE}" ]; then
    echo "GATE HALTED: ${PENDING_FILE} exists (a run died between fast-forward and mark-merged):" >&2
    cat "${PENDING_FILE}" >&2
    echo "The coordinator must verify integration against the unsafe registry, then remove it." >&2
    exit 1
fi
if [ -e "${HALT_FILE}" ]; then
    echo "GATE HALTED: ${HALT_FILE} exists:" >&2
    cat "${HALT_FILE}" >&2
    echo "The coordinator must clear it (rm the file) after resolving the blocker." >&2
    exit 1
fi

# --- Take the merge lock and hold it until this process exits ---
# Child commands run with fd 9 closed (9>&-) so a stray background process can
# never keep the lock after the gate has finished.
exec 9>"${MERGE_LOCK}" || fail "cannot open ${MERGE_LOCK}"
step "waiting for ${MERGE_LOCK}"
flock -w "${LOCK_WAIT_SECONDS}" 9 || fail "could not take ${MERGE_LOCK} within ${LOCK_WAIT_SECONDS}s"
# The lock holder before us may have halted the gate while we waited.
if [ -e "${HALT_FILE}" ] || [ -e "${PENDING_FILE}" ]; then
    fail "gate halted while waiting for the lock (${HALT_FILE})"
fi

mkdir -p "${LOG_DIR}"
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-task${TASK_ID}"
RUN_LOG="${LOG_DIR}/${RUN_ID}.log"
exec > >(tee -a "${RUN_LOG}") 2>&1
echo "gate run ${RUN_ID}: branch=${BRANCH} task=#${TASK_ID} agent=${PORTDB_AGENT}"

is_clean() { [ -z "$(git -C "$1" status --porcelain 2>&1)" ]; }

# --- 2. Dirty-tree refusals ---
step "checking trees are clean"
git -C "${INTEG}" rev-parse --git-dir >/dev/null 2>&1 || fail "integration worktree ${INTEG} is not a git checkout"
git -C "${INTEG}" rev-parse --verify -q "refs/heads/${BRANCH}" >/dev/null || fail "branch ${BRANCH} does not exist"
[ "$(git -C "${INTEG}" symbolic-ref -q HEAD)" = "refs/heads/${INTEG_BRANCH}" ] \
    || fail "${INTEG} does not have ${INTEG_BRANCH} checked out"
is_clean "${INTEG}" || fail "integration worktree ${INTEG} is dirty"
BRANCH_TIP="$(git -C "${INTEG}" rev-parse "refs/heads/${BRANCH}")" || fail "cannot resolve ${BRANCH}"
BAD_IDENTITY="$(git -C "${INTEG}" log --format='%an <%ae>%n%cn <%ce>' "${INTEG_BRANCH}..${BRANCH_TIP}" | grep -vxF "${AGREED_IDENTITY}" | sort -u)"
[ -z "${BAD_IDENTITY}" ] || fail "commits on ${BRANCH} not authored and committed as ${AGREED_IDENTITY}: ${BAD_IDENTITY}"
BRANCH_WORKTREE="$(git -C "${INTEG}" worktree list --porcelain | awk -v b="refs/heads/${BRANCH}" '
    /^worktree /{w=substr($0,10)} /^branch /{ if ($2==b) print w }')"
if [ -n "${BRANCH_WORKTREE}" ]; then
    is_clean "${BRANCH_WORKTREE}" || fail "branch worktree ${BRANCH_WORKTREE} has uncommitted changes (commit them first)"
fi
SCRATCH_MARKER_NAME="brook-gate-scratch"
scratch_git_dir() { git -C "${SCRATCH}" rev-parse --absolute-git-dir 2>/dev/null; }
if [ ! -e "${SCRATCH}" ]; then
    echo "creating scratch checkout ${SCRATCH}"
    git -C "${INTEG}" worktree add --detach "${SCRATCH}" "${INTEG_BRANCH}" || fail "cannot create scratch checkout"
    echo "created by rust_bootstrap_gate.sh for ${INTEG}" > "$(scratch_git_dir)/${SCRATCH_MARKER_NAME}" || fail "cannot mark the scratch checkout"
fi
# reset --hard and clean destroy work, so they only ever touch a verified
# dedicated scratch: another worktree of this repo, never the integration
# worktree, detached, and carrying the marker this gate wrote when it made it.
SCRATCH_GIT_DIR="$(scratch_git_dir)" || fail "scratch ${SCRATCH} is not a git checkout"
[ "$(realpath "${SCRATCH}")" != "$(realpath "${INTEG}")" ] || fail "scratch must not be the integration worktree"
[ "$(realpath "$(git -C "${SCRATCH}" rev-parse --path-format=absolute --git-common-dir)")" = "$(realpath "$(git -C "${INTEG}" rev-parse --path-format=absolute --git-common-dir)")" ] \
    || fail "scratch ${SCRATCH} belongs to a different repository"
[ "${SCRATCH_GIT_DIR}" != "$(git -C "${INTEG}" rev-parse --absolute-git-dir)" ] || fail "scratch shares the integration git dir"
git -C "${SCRATCH}" symbolic-ref -q HEAD >/dev/null && fail "scratch ${SCRATCH} is on a branch; it must be a detached gate checkout"
[ -f "${SCRATCH_GIT_DIR}/${SCRATCH_MARKER_NAME}" ] || fail "scratch ${SCRATCH} has no ${SCRATCH_MARKER_NAME} marker; refusing to reset or clean it"
# The scratch checkout is the gate's own: drop modified and untracked leftovers (the smoke test leaves a disk image).
git -C "${SCRATCH}" reset --hard -q 9>&-
git -C "${SCRATCH}" clean -fdq 9>&-
is_clean "${SCRATCH}" || fail "scratch checkout ${SCRATCH} is dirty"

# --- 3. Memory ---
step "checking memory"
free -g
AVAILABLE_GB="$(free -g | awk '/^Mem:/{print $7}')"
[ "${AVAILABLE_GB:-0}" -ge "${MIN_AVAILABLE_GB}" ] \
    || fail "only ${AVAILABLE_GB:-0} GB available, need ${MIN_AVAILABLE_GB} GB (build + 8 GB QEMU guest)"

# --- Build and host-test helpers ---
# The baseline is not all green, so the gate compares SETS against a baseline
# recorded for the current rust/integration sha (in ${STATE_DIR}):
#   baseline-<sha>.builds.txt  normalized failing build targets (core: / host:)
#   baseline-<sha>.txt         failing or not-run host test names
#   baseline-<sha>.tests.txt   every host test name that exists
# The candidate must have no build failure and no test failure outside those
# sets, must still contain every baseline test, and ctest output must be a
# complete, self-consistent run.
# build.sh skips its own host-test step: the gate builds and compares them itself (see build.sh).
BUILD_CMD="${GATE_BUILD_CMD:-BROOK_SKIP_HOST_TESTS=1 scripts/build.sh Release}"
HOST_CONFIGURE_EXIT=100
DEFAULT_HOST_BUILD_CMD='rm -rf build/release/host_tests && cmake -S src/tests/host -B build/release/host_tests -G Ninja -DCMAKE_CXX_COMPILER="${HOST_CXX:-c++}" -DCMAKE_C_COMPILER="${HOST_CC:-cc}" -DCMAKE_BUILD_TYPE=Release -DBROOK_ROOT="$PWD" || exit 100; ninja -C build/release/host_tests -k 0 -j8'
HOST_BUILD_CMD="${GATE_HOST_BUILD_CMD:-${DEFAULT_HOST_BUILD_CMD}}"
CTEST_CMD="${GATE_CTEST_CMD:-ctest --test-dir build/release/host_tests -LE stress -j8 --timeout 600}"
CTEST_LIST_CMD="${GATE_CTEST_LIST_CMD:-ctest --test-dir build/release/host_tests -LE stress -N}"
SMOKE_CMD="${GATE_SMOKE_CMD:-scripts/smoke-test.sh --release --scenario=boot}"
STATE_DIR="${GATE_STATE_DIR:-${BUILD_ROOT}/rust-gate}"
export CMAKE_BUILD_PARALLEL_LEVEL="${JOBS}"
mkdir -p "${STATE_DIR}"

init_submodules() {
    git -C "${SCRATCH}" submodule update --init --recursive -- vendor/uefi-headers src/third_party/fatfs 9>&- \
        >/dev/null 2>&1 || true
}

# Normalized failing build targets from a ninja log: "FAILED: [code=1] a b"
# becomes "<prefix>:a b" with the checkout path removed, sorted, unique.
failed_targets() {
    grep '^FAILED:' "$2" | sed -E "s/^FAILED: (\\[code=[0-9]+\\] )?//; s#${SCRATCH}#<root>#g; s/[[:space:]]+\$//; s/^/$1:/" | sort -u
}

# Build core (build.sh) and host tests, writing the failing targets to $2.
# Host tests always build in a fresh directory so a failed compile can never
# leave an old binary for ctest to run.
build_tree() {
    local out="${LOG_DIR}/${RUN_ID}.build.$1.log" hostout="${LOG_DIR}/${RUN_ID}.hostbuild.$1.log" rc
    step "Release build (-j${JOBS}) under ${BUILD_LOCK}"
    ( cd "${SCRATCH}" && flock "${BUILD_LOCK}" bash -c "${BUILD_CMD}" 9>&- ) 2>&1 | tee "${out}"
    rc="${PIPESTATUS[0]}"
    # Only exit classes 0 (ok) and 1 (ninja reported failed targets) are understood; a signal or other code is not a result.
    { [ "${rc}" -eq 0 ] || [ "${rc}" -eq 1 ]; } || fail "core build exited ${rc} (killed or crashed); see ${out}"
    failed_targets core "${out}" > "$2.core"
    if [ "${rc}" -ne 0 ] && [ ! -s "$2.core" ]; then
        fail "core build failed without naming a failing target (configure error?); see ${out}"
    fi
    step "host tests build in a fresh directory"
    ( cd "${SCRATCH}" && flock "${BUILD_LOCK}" bash -c "${HOST_BUILD_CMD}" 9>&- ) > "${hostout}" 2>&1
    rc=$?
    [ "${rc}" -ne "${HOST_CONFIGURE_EXIT}" ] || fail "host test configure failed; see ${hostout}"
    { [ "${rc}" -eq 0 ] || [ "${rc}" -eq 1 ]; } || fail "host test build exited ${rc} (killed or crashed); see ${hostout}"
    failed_targets host "${hostout}" > "$2.host"
    if [ "${rc}" -ne 0 ] && [ ! -s "$2.host" ]; then
        fail "host test build failed without naming a failing target; see ${hostout}"
    fi
    cat "$2.core" "$2.host" | sort -u > "$2"
    rm -f "$2.core" "$2.host"
}

# Run ctest and write, for prefix $1: $1.fails (failing or not-run names) and
# $1.tests (all names). Refuses incomplete or inconsistent ctest output.
run_host_tests() {
    local prefix="$1" log="${LOG_DIR}/${RUN_ID}.ctest.$2.log" listlog="${LOG_DIR}/${RUN_ID}.ctestlist.$2.log"
    local rc summary_line total failed ran listed parsed
    step "host tests (${2}): ctest -LE stress"
    ( cd "${SCRATCH}" && bash -c "${CTEST_LIST_CMD}" 9>&- ) > "${listlog}" 2>&1 || fail "ctest -N failed (see ${listlog})"
    sed -nE 's/^[[:space:]]*Test +#[0-9]+: (.+)$/\1/p' "${listlog}" | sort > "${prefix}.tests"
    # ctest shares the build lock so it never competes with another build; 99 means flock itself failed.
    ( cd "${SCRATCH}" && flock -E 99 -w 7200 "${BUILD_LOCK}" bash -c "${CTEST_CMD}" 9>&- ) > "${log}" 2>&1
    rc=$?
    [ "${rc}" -ne 99 ] || fail "could not take ${BUILD_LOCK} for ctest (see ${log})"
    { [ "${rc}" -eq 0 ] || [ "${rc}" -eq 8 ]; } || fail "ctest exited ${rc} (only 0 and 8 are results; killed or interrupted?) see ${log}"
    tail -25 "${log}"
    summary_line="$(grep -E '^[0-9]+% tests passed, [0-9]+ tests failed out of [0-9]+$' "${log}")"
    [ "$(printf '%s\n' "${summary_line}" | grep -c .)" -eq 1 ] || fail "ctest has no single final summary (interrupted or malformed run; see ${log})"
    TEST_SUMMARY="${summary_line}"
    failed="$(printf '%s' "${summary_line}" | sed -E 's/^.* ([0-9]+) tests failed out of [0-9]+$/\1/')"
    total="$(printf '%s' "${summary_line}" | sed -E 's/^.* out of ([0-9]+)$/\1/')"
    ran="$(grep -cE '^[[:space:]]*[0-9]+/[0-9]+ Test +#[0-9]+: ' "${log}")"
    listed="$(grep -c . "${prefix}.tests")"
    # Every listed test must have exactly one result row: a duplicate row cannot stand in for a missing test.
    sed -nE 's/^[[:space:]]*[0-9]+\/[0-9]+ Test +#[0-9]+: ([^ ]+).*$/\1/p' "${log}" | sort > "${prefix}.ran"
    [ "$(sort -u "${prefix}.ran" | wc -l)" -eq "${ran}" ] || fail "ctest printed duplicate result rows (see ${log})"
    [ -z "$(comm -3 "${prefix}.ran" "${prefix}.tests")" ] || fail "ctest result rows do not match the ctest -N list (see ${log})"
    [ "${ran}" -eq "${total}" ] || fail "ctest ran ${ran} tests but its summary says ${total} (see ${log})"
    [ "${listed}" -eq "${total}" ] || fail "ctest -N lists ${listed} tests but the summary says ${total}"
    if [ "${failed}" -eq 0 ]; then
        [ "${rc}" -eq 0 ] || fail "ctest exited ${rc} with no failures reported (see ${log})"
    else
        [ "${rc}" -ne 0 ] || fail "ctest reports ${failed} failures but exited 0 (see ${log})"
    fi
    sed -n '/^The following tests FAILED:/,$p' "${log}" | sed -nE 's/^[[:space:]]*[0-9]+ - (.+) \(([^)]*)\).*$/\1/p' | sort -u > "${prefix}.fails"
    parsed="$(grep -c . "${prefix}.fails")"
    [ "${parsed}" -eq "${failed}" ] || fail "parsed ${parsed} failing test names but the summary says ${failed} (see ${log})"
    [ -z "$(comm -23 "${prefix}.fails" "${prefix}.tests")" ] || fail "a failing test is not in the ctest -N list (see ${log})"
}

# --- 4a. Baseline failure sets for the current rust/integration ---
BASE_SHA="$(git -C "${INTEG}" rev-parse "${INTEG_BRANCH}")"
BASELINE_PREFIX="${STATE_DIR}/baseline-v2-${BASE_SHA}"
BASELINE_FILE="${BASELINE_PREFIX}.txt"
BASELINE_FRESH=0
if [ ! -e "${BASELINE_PREFIX}.complete" ]; then
    step "recording the baseline sets at ${BASE_SHA}"
    git -C "${SCRATCH}" checkout --detach "${BASE_SHA}" || fail "cannot check out the baseline in scratch"
    init_submodules
    build_tree baseline "${BASELINE_PREFIX}.builds.txt"
    run_host_tests "${BASELINE_PREFIX}.tmp" baseline
    mv "${BASELINE_PREFIX}.tmp.fails" "${BASELINE_FILE}"; mv "${BASELINE_PREFIX}.tmp.tests" "${BASELINE_PREFIX}.tests.txt"
    touch "${BASELINE_PREFIX}.complete"
    BASELINE_FRESH=1
    echo "baseline: ${TEST_SUMMARY}; $(grep -c . "${BASELINE_FILE}") failing tests, $(grep -c . "${BASELINE_PREFIX}.builds.txt") failing build targets recorded under ${BASELINE_PREFIX}.*"
fi

# --- 4b. Rebase in the scratch checkout, never in anyone's worktree ---
step "rebasing ${BRANCH} at ${BRANCH_TIP} onto ${BASE_SHA} in ${SCRATCH}"
# Both ends are exact shas captured under the lock, so a branch that moves now
# cannot change what is tested or reviewed.
git -C "${SCRATCH}" checkout --detach "${BRANCH_TIP}" || fail "cannot check out ${BRANCH_TIP} in scratch"
if ! git -C "${SCRATCH}" rebase "${BASE_SHA}"; then
    git -C "${SCRATCH}" rebase --abort 2>/dev/null
    git -C "${SCRATCH}" checkout --detach "${BASE_SHA}" 2>/dev/null
    fail "rebase onto ${INTEG_BRANCH} conflicts; the author must rebase and resolve"
fi
CANDIDATE_SHA="$(git -C "${SCRATCH}" rev-parse HEAD)"
echo "candidate sha: ${CANDIDATE_SHA}"
# The scratch checkout must be exactly the candidate, with no modified tracked files.
require_scratch_candidate() {
    [ "$(git -C "${SCRATCH}" rev-parse HEAD)" = "${CANDIDATE_SHA}" ] || fail "scratch HEAD is not the candidate $1"
    [ -z "$(git -C "${SCRATCH}" status --porcelain --untracked-files=no)" ] || fail "scratch checkout has modified tracked files $1"
}
init_submodules

# --- 5a/5b. Build and host tests of the candidate ---
CANDIDATE_PREFIX="${LOG_DIR}/${RUN_ID}.candidate"
if [ "${CANDIDATE_SHA}" = "${BASE_SHA}" ] && [ "${BASELINE_FRESH}" -eq 1 ]; then
    echo "candidate is the baseline tree and was just built and tested; reusing the result"
    cp "${BASELINE_PREFIX}.builds.txt" "${CANDIDATE_PREFIX}.builds"
    cp "${BASELINE_FILE}" "${CANDIDATE_PREFIX}.fails"; cp "${BASELINE_PREFIX}.tests.txt" "${CANDIDATE_PREFIX}.tests"
else
    build_tree candidate "${CANDIDATE_PREFIX}.builds"
    run_host_tests "${CANDIDATE_PREFIX}" candidate
fi
NEW_BUILD_FAILURES="$(comm -13 "${BASELINE_PREFIX}.builds.txt" "${CANDIDATE_PREFIX}.builds")" || fail "comm failed on build target sets"
[ -z "${NEW_BUILD_FAILURES}" ] || { echo "NEW build failures versus the baseline:" >&2; echo "${NEW_BUILD_FAILURES}" >&2; fail "build regressed against the baseline"; }
NEW_FAILURES="$(comm -13 "${BASELINE_FILE}" "${CANDIDATE_PREFIX}.fails")" || fail "comm failed on test failure sets"
[ -z "${NEW_FAILURES}" ] || { echo "NEW host test failures versus the baseline:" >&2; echo "${NEW_FAILURES}" >&2; fail "host tests regressed against the baseline"; }
MISSING_TESTS="$(comm -23 "${BASELINE_PREFIX}.tests.txt" "${CANDIDATE_PREFIX}.tests")" || fail "comm failed on test lists"
# A test may vanish only when a commit in the candidate names it in a "Removes-Test: <name>" trailer
# (for example a golden capture deleted at cutover); any other disappearance is a silent loss.
DECLARED_REMOVALS="$(git -C "${SCRATCH}" log --format='%(trailers:key=Removes-Test,valueonly)' "${BASE_SHA}..${CANDIDATE_SHA}" | sed '/^$/d' | sort -u)"
UNDECLARED_MISSING="$(comm -23 <(printf '%s\n' "${MISSING_TESTS}" | sed '/^$/d' | sort -u) <(printf '%s\n' "${DECLARED_REMOVALS}"))"
[ -z "${MISSING_TESTS}" ] || echo "baseline tests missing from the candidate (declared removals: ${DECLARED_REMOVALS:-none}):" >&2
[ -z "${MISSING_TESTS}" ] || echo "${MISSING_TESTS}" >&2
[ -z "${UNDECLARED_MISSING}" ] || fail "tests disappeared without a Removes-Test trailer"
echo "host tests: no new build or test failures (${TEST_SUMMARY}; $(grep -c . "${CANDIDATE_PREFIX}.fails") baseline test failures remain)"

# --- 5c. QEMU boot smoke, one guest at a time, 8 GB ---
step "QEMU boot smoke under ${QEMU_LOCK}"
SMOKE_LOG="${LOG_DIR}/${RUN_ID}.smoke.log"
( cd "${SCRATCH}" && BROOK_MEMORY=8G BROOK_INITRD_KIB="${GATE_INITRD_KIB:-16384}" flock "${QEMU_LOCK}" bash -c "${SMOKE_CMD}" 9>&- ) 2>&1 | tee "${SMOKE_LOG}"
[ "${PIPESTATUS[0]}" -eq 0 ] || fail "boot smoke failed (see ${SMOKE_LOG})"

# --- 5d. PCR4 loader checks: run whenever present; never allowed to vanish ---
loader_checker() {  # name, then the command to run in the scratch checkout
    local name="$1"; shift
    local in_base=0 in_candidate=0
    # Committed presence, not the filesystem: a generated untracked file must not mask a deletion.
    git -C "${INTEG}" cat-file -e "${BASE_SHA}:scripts/${name}" 2>/dev/null && in_base=1
    git -C "${SCRATCH}" cat-file -e "${CANDIDATE_SHA}:scripts/${name}" 2>/dev/null && in_candidate=1
    if [ "${in_base}" -eq 1 ] && [ "${in_candidate}" -eq 0 ]; then
        fail "scripts/${name} exists on ${INTEG_BRANCH} but the candidate removes it"
    fi
    if [ "${in_candidate}" -eq 0 ]; then
        echo "(scripts/${name} does not exist yet; skipped)"
        return 0
    fi
    step "loader check: ${name}"
    ( cd "${SCRATCH}" && "$@" 9>&- )
    local rc=$?
    if [ "${rc}" -ne 0 ]; then
        [ "${name}" != "check_loader_hash.sh" ] || [ "${rc}" -ne 4 ] || \
            portdb blocker add "loader determinism control failed at ${CANDIDATE_SHA} (task #${TASK_ID})" --task "${TASK_ID}" --assignee claude-coordinator
        fail "${name} failed (exit ${rc})"
    fi
}
require_scratch_candidate "before the loader checks"
loader_checker check_loader_closure.py python3 scripts/check_loader_closure.py --root "${SCRATCH}" --diff "${BASE_SHA}"
loader_checker check_loader_hash.sh bash scripts/check_loader_hash.sh --base "${BASE_SHA}" "${CANDIDATE_SHA}"

# --- 6. Re-read the task in the DB ---
step "re-reading task #${TASK_ID}"
TASK_JSON="$(portdb --json task show "${TASK_ID}")" || fail "cannot read task #${TASK_ID}"
NEEDS_RECEIPT=0
[ "${CANDIDATE_SHA}" = "${BASE_SHA}" ] || NEEDS_RECEIPT=1
TASK_CHECK="$(printf '%s' "${TASK_JSON}" | python3 -c '
import json, re, sys
agent, tip, needs_receipt = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
task = json.load(sys.stdin)
if task.get("owner") != agent:
    print("task #%s is owned by %r, not %r" % (task["id"], task.get("owner"), agent)); sys.exit(1)
if task.get("status") not in ("in_progress", "review"):
    print("task #%s is %r, not in_progress or review" % (task["id"], task.get("status"))); sys.exit(1)
if needs_receipt:
    vendor = lambda name: (name or "").split("-")[0]
    line_re = re.compile(r"^review-receipt: #(\d+) author=(\S+) reviewer=(\S+) verdict=([A-Z_]+) sha=([0-9a-f]{7,40})(?:[.\s].*)?$")
    latest = {}  # reviewer (the real note author) -> (note id, verdict, sha)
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
                latest[reviewer] = (note["id"], m.group(4), m.group(5))
    verdicts = [(v, True) for _, v, sha in latest.values()]
    if any(v != "APPROVE" and at_tip for v, at_tip in verdicts):
        print("a latest reviewer receipt for task #%s at %s is not APPROVE" % (task["id"], tip[:12])); sys.exit(1)
    if not any(v == "APPROVE" and at_tip for v, at_tip in verdicts):
        print("no other-vendor APPROVE review receipt for task #%s at the branch tip %s" % (task["id"], tip[:12])); sys.exit(1)
if task.get("milestone") not in (None, "", "M0"):
    sys.exit(2)  # later milestones need the rust-m0 tag
' "${PORTDB_AGENT}" "${BRANCH_TIP}" "${NEEDS_RECEIPT}")"
TASK_RC=$?
case "${TASK_RC}" in
    0) ;;
    2)
        git -C "${INTEG}" rev-parse --verify -q "refs/tags/rust-m0" >/dev/null \
            || fail "task #${TASK_ID} is a later-milestone task and tag rust-m0 does not exist yet" ;;
    *) fail "${TASK_CHECK}" ;;
esac

# --- 7. gate-check immediately before the fast-forward ---
step "portdb gate-check on the candidate"
require_scratch_candidate "before gate-check"
portdb gate-check --root "${SCRATCH}"
GATE_RC=$?
[ "${GATE_RC}" -eq 0 ] || fail "gate-check refused the merge (exit ${GATE_RC}): ABORT raised or unsafe registry not approved"

# --- 8. Fast-forward ---
step "fast-forwarding ${INTEG_BRANCH} to ${CANDIDATE_SHA}"
[ "$(git -C "${INTEG}" symbolic-ref -q HEAD)" = "refs/heads/${INTEG_BRANCH}" ] || fail "${INTEG} no longer has ${INTEG_BRANCH} checked out"
[ "$(git -C "${INTEG}" rev-parse HEAD)" = "${BASE_SHA}" ] || fail "${INTEG_BRANCH} is no longer at the tested base ${BASE_SHA}"
is_clean "${INTEG}" || fail "integration worktree ${INTEG} became dirty before the fast-forward"
echo "task #${TASK_ID} ${BRANCH} ${CANDIDATE_SHA} ff from ${BASE_SHA}" > "${PENDING_FILE}" || fail "cannot write ${PENDING_FILE}"
git -C "${INTEG}" merge --ff-only "${CANDIDATE_SHA}" || { rm -f "${PENDING_FILE}"; fail "fast-forward refused; ${INTEG_BRANCH} moved or the candidate does not descend from it"; }
if [ "$(git -C "${INTEG}" rev-parse HEAD)" != "${CANDIDATE_SHA}" ]; then
    echo "integration HEAD is not the candidate after the fast-forward" > "${HALT_FILE}"
    fail "integration HEAD $(git -C "${INTEG}" rev-parse HEAD) != candidate ${CANDIDATE_SHA}; gate halted"
fi
echo "merged: ${INTEG_BRANCH} is now $(git -C "${INTEG}" rev-parse HEAD)"

# --- 9. Record merged unsafe sites; halt on disagreement ---
step "portdb unsafe mark-merged"
INTEG_HEAD="$(git -C "${INTEG}" rev-parse HEAD)"
if ! portdb unsafe mark-merged --root "${INTEG}" --commit "${INTEG_HEAD}"; then
    MSG="mark-merged failed after merging ${BRANCH} (task #${TASK_ID}) at ${INTEG_HEAD}: integration and the unsafe registry disagree"
    echo "ALERT: ${MSG}" >&2
    echo "${MSG}" > "${HALT_FILE}"
    portdb blocker add "${MSG}" --task "${TASK_ID}" --assignee claude-coordinator
    "${MC_BIN}" event --who "rust-bootstrap-gate" "ALERT: ${MSG}; merges halted" \
        || echo "(mc alert could not be posted; blocker and ${HALT_FILE} are the record)" >&2
    exit 3
fi
rm -f "${PENDING_FILE}"

# --- Baseline summary, recorded as a task note ---
step "summary"
ELF="${SCRATCH}/build/release/kernel/BROOK.elf"
ELF_SIZE="$(stat -c %s "${ELF}" 2>/dev/null || echo missing)"
LOADER_SHAS="$(cd "${SCRATCH}/build/release" 2>/dev/null && find . -name '*.efi' -print0 2>/dev/null | sort -z | xargs -0 -r sha256sum | awk '{printf "%s=%s; ", $2, substr($1,1,16)}')"
BASELINE_COUNT="$(grep -c . "${BASELINE_FILE}")"
SUMMARY="gate run ${RUN_ID}: merged ${BRANCH} -> ${INTEG_BRANCH} at ${INTEG_HEAD}; host tests: ${TEST_SUMMARY:-unknown}, ${BASELINE_COUNT:-?} baseline failures, list ${BASELINE_FILE}; BROOK.elf ${ELF_SIZE} bytes; loaders: ${LOADER_SHAS:-none}; smoke log ${SMOKE_LOG}; run log ${RUN_LOG}"
echo "${SUMMARY}"
portdb note add "${SUMMARY}" --task "${TASK_ID}" || true
exit 0
