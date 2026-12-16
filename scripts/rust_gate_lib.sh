# shellcheck shell=bash
#
# rust_gate_lib.sh -- shared pieces of the Rust port merge flow, sourced by
# scripts/rust_merge_queue.sh (task branches) and scripts/rust_mainline_sync.sh
# (the coordinator's C++ mainline merges). The gate itself, the checks run on
# one sha, is scripts/rust_gate.sh. See docs/brook/rust-gate.md.
#
# The caller sets SCRIPT_DIR before sourcing. Everything here is plain
# functions and constants; nothing runs at source time except the defaults.

BUILD_ROOT="${GATE_BUILD_ROOT:-/data/Programming/Codex/Brook/build}"
INTEG_BRANCH="rust/integration"
INTEG="${GATE_INTEG_WORKTREE:-${BUILD_ROOT}/rust-integ}"
# The persistent warm worktree every merge is rebased, gated and built in.
QUEUE="${GATE_QUEUE_WORKTREE:-${BUILD_ROOT}/rust-gate-queue}"
QUEUE_MARKER_NAME="brook-gate-queue"
MERGE_LOCK="${GATE_MERGE_LOCK:-/tmp/brook-rust-merge.lock}"
HALT_FILE="${GATE_HALT_FILE:-/tmp/brook-rust-gate-halted}"
# Written just before the fast-forward and removed only after mark-merged
# succeeds; a leftover means a run died between the two steps.
PENDING_FILE="${GATE_PENDING_FILE:-/tmp/brook-rust-gate-pending}"
LOCK_WAIT_SECONDS="${GATE_LOCK_WAIT_SECONDS:-7200}"
AGREED_NAME="Brook Agent"
AGREED_EMAIL="noreply@brook.invalid"
AGREED_IDENTITY="${AGREED_NAME} <${AGREED_EMAIL}>"
LOG_DIR="${GATE_LOG_DIR:-/data/Programming/Brook/notes/rust-port/gate-logs}"
PORTDB_TOOL="${PORTDB_TOOL:-/data/Programming/Brook/notes/rust-port/portdb.py}"
MC_BIN="${GATE_MC_BIN:-mc}"
RUST_GATE_CMD="${GATE_RUST_GATE_CMD:-${SCRIPT_DIR}/rust_gate.sh}"
# The queue's own step cache. Author runs (with their own BROOK_CARGO,
# GATE_NO_NIX or GATE_INITRD_KIB overrides) write build/rust-gate; the queue
# must never skip a step on a PASS it did not record itself.
QUEUE_STATE_DIR="${GATE_QUEUE_STATE_DIR:-${BUILD_ROOT}/rust-gate-queue-state}"
# Review split (Ian, 16 Dec, DECISIONS-rust.md): a per-task receipt is needed
# for these tiers, or when the change touches a path in the review list. The
# list is read from the copy next to this script, the integration copy when the
# queue runs from build/rust-integ, so a candidate cannot relax its own check.
RECEIPT_TIERS="hard design coordinator"
# Tiers that may merge on the gate alone. An unknown or missing tier needs a receipt.
BULK_REVIEW_TIERS="rote split review"
REVIEW_PATHS_FILE="${GATE_REVIEW_PATHS:-${SCRIPT_DIR}/rust_review_paths.list}"
# Finds the parity tests that declare deviations from the C++ (#118). Like the
# list, it runs from the queue's own scripts directory.
PARITY_DEVIATIONS_TOOL="${GATE_PARITY_DEVIATIONS_TOOL:-${SCRIPT_DIR}/check_parity_deviations.py}"
# Merges that went in without a per-task receipt, one line each, for the bulk reviewer.
REVIEW_LEDGER="${GATE_REVIEW_LEDGER:-/data/Programming/Brook/notes/rust-port/bulk-review-ledger.txt}"
# Only the coordinator merges mainline, and only commits that are on it.
MAINLINE_AGENT="claude-coordinator"
MAINLINE_BRANCH="${GATE_MAINLINE_BRANCH:-main}"
# Runtime disk an older run-qemu.sh left at the checkout root (it moved under
# build/ in #83). It is scratch, never a change, so it never makes a tree dirty.
STRAY_DISK_IMAGE="brook_tmp_disk.img"

gate_fail() { echo "GATE FAIL: $*" >&2; exit 1; }
gate_step() { echo; echo "==> $*"; }
portdb() { python3 "${PORTDB_TOOL}" --agent "${PORTDB_AGENT}" "$@"; }

# Every commit the flow writes (rebase, merge) carries the agreed identity.
gate_export_identity() {
    export GIT_AUTHOR_NAME="${AGREED_NAME}" GIT_COMMITTER_NAME="${AGREED_NAME}"
    export GIT_AUTHOR_EMAIL="${AGREED_EMAIL}" GIT_COMMITTER_EMAIL="${AGREED_EMAIL}"
}

# Headless, locale-stable, like-for-like environment for builds and tests.
gate_export_environment() {
    gate_export_identity
    # sort and comm must agree on one collation.
    export LC_ALL=C
    # Host tests and QEMU stay headless (no GUI windows on the build host).
    unset WAYLAND_DISPLAY DISPLAY
    # test_brook_session_env reads XDG_CONFIG_DIRS; clear it so every run sees the same value.
    unset XDG_CONFIG_DIRS
}

# Porcelain status without the stray runtime disk image.
gate_status() {
    git -C "$1" status --porcelain 2>&1 | grep -vxF "?? ${STRAY_DISK_IMAGE}"
}
gate_is_clean() { [ -z "$(gate_status "$1")" ]; }
gate_note_stray_disk() {
    if [ -e "$1/${STRAY_DISK_IMAGE}" ]; then
        echo "(ignoring stray ${STRAY_DISK_IMAGE} in $1: scratch disk from an older run-qemu.sh, not a change)"
    fi
}

# Every commit selected must be authored and committed as the agreed identity.
# $1 = repository, $2 = what to call the commits, then git log revision arguments.
gate_require_identity() {
    local repository="$1" what="$2" bad; shift 2
    bad="$(git -C "${repository}" log --format='%h author=%an <%ae> committer=%cn <%ce>' "$@" \
        | grep -vF "author=${AGREED_IDENTITY} committer=${AGREED_IDENTITY}")"
    [ -z "${bad}" ] && return 0
    echo "Commits in ${what} must be authored AND committed as ${AGREED_IDENTITY}:" >&2
    echo "${bad}" >&2
    echo "Fix: export GIT_AUTHOR_NAME/GIT_COMMITTER_NAME=\"${AGREED_NAME}\" and" \
         "GIT_AUTHOR_EMAIL/GIT_COMMITTER_EMAIL=${AGREED_EMAIL} in the SAME command as the" \
         "rebase or commit (a 'rebase --continue' without them records your git identity" \
         "as committer), then rewrite: git rebase --exec 'git commit --amend --no-edit --reset-author' <base>" >&2
    gate_fail "${what} carries a non-${AGREED_NAME} author or committer"
}

gate_refuse_if_halted() {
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
}

# Take the merge lock on fd 9 and keep it until the process exits. Children run
# with fd 9 closed (9>&-) so a stray background process never keeps the lock.
gate_take_merge_lock() {
    exec 9>"${MERGE_LOCK}" || gate_fail "cannot open ${MERGE_LOCK}"
    gate_step "waiting for ${MERGE_LOCK}"
    flock -w "${LOCK_WAIT_SECONDS}" 9 || gate_fail "could not take ${MERGE_LOCK} within ${LOCK_WAIT_SECONDS}s"
    # The holder before us may have halted the flow while we waited.
    gate_refuse_if_halted
}

# Send this run's output to a log in LOG_DIR as well as the terminal.
gate_start_run_log() {
    mkdir -p "${LOG_DIR}"
    RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$1"
    RUN_LOG="${LOG_DIR}/${RUN_ID}.log"
    # tee must not inherit the merge lock (fd 9): a stray child still holding
    # stdout would keep tee, and so the lock, alive after the script exits.
    exec > >(exec tee -a "${RUN_LOG}" 9>&-) 2>&1
}

gate_require_integration() {
    git -C "${INTEG}" rev-parse --git-dir >/dev/null 2>&1 || gate_fail "integration worktree ${INTEG} is not a git checkout"
    [ "$(git -C "${INTEG}" symbolic-ref -q HEAD)" = "refs/heads/${INTEG_BRANCH}" ] \
        || gate_fail "${INTEG} does not have ${INTEG_BRANCH} checked out"
    gate_note_stray_disk "${INTEG}"
    gate_is_clean "${INTEG}" || gate_fail "integration worktree ${INTEG} is dirty"
}

# The queue worktree is reset and cleaned before every run, so it must be
# verifiably the flow's own: another worktree of the same repository, never the
# integration worktree, detached, and carrying the marker written when it was
# made. Its ignored build/ directory survives (git clean without -x): that is
# what keeps it warm.
gate_prepare_queue_worktree() {
    local queue_git_dir
    if [ ! -e "${QUEUE}" ]; then
        echo "creating the queue worktree ${QUEUE}"
        git -C "${INTEG}" worktree add --detach "${QUEUE}" "${INTEG_BRANCH}" 9>&- || gate_fail "cannot create ${QUEUE}"
        echo "created by the Rust merge queue for ${INTEG}" \
            > "$(git -C "${QUEUE}" rev-parse --absolute-git-dir)/${QUEUE_MARKER_NAME}" || gate_fail "cannot mark ${QUEUE}"
    fi
    queue_git_dir="$(git -C "${QUEUE}" rev-parse --absolute-git-dir 2>/dev/null)" || gate_fail "${QUEUE} is not a git checkout"
    [ "$(realpath "${QUEUE}")" != "$(realpath "${INTEG}")" ] || gate_fail "the queue worktree must not be the integration worktree"
    [ "$(realpath "$(git -C "${QUEUE}" rev-parse --path-format=absolute --git-common-dir)")" = \
      "$(realpath "$(git -C "${INTEG}" rev-parse --path-format=absolute --git-common-dir)")" ] \
        || gate_fail "${QUEUE} belongs to a different repository"
    [ "${queue_git_dir}" != "$(git -C "${INTEG}" rev-parse --absolute-git-dir)" ] || gate_fail "${QUEUE} shares the integration git dir"
    if git -C "${QUEUE}" symbolic-ref -q HEAD >/dev/null; then
        gate_fail "${QUEUE} is on a branch; it must be a detached queue checkout"
    fi
    [ -f "${queue_git_dir}/${QUEUE_MARKER_NAME}" ] || gate_fail "${QUEUE} has no ${QUEUE_MARKER_NAME} marker; refusing to reset or clean it"
    git -C "${QUEUE}" rebase --abort >/dev/null 2>&1 9>&-
    git -C "${QUEUE}" merge --abort >/dev/null 2>&1 9>&-
    git -C "${QUEUE}" reset --hard -q 9>&-
    git -C "${QUEUE}" clean -fdq 9>&-
    gate_is_clean "${QUEUE}" || gate_fail "queue worktree ${QUEUE} is dirty after reset"
}

gate_init_submodules() {
    git -C "${QUEUE}" submodule update --init --recursive -- vendor/uefi-headers src/third_party/fatfs 9>&- \
        >/dev/null 2>&1 || true
}

# The queue checkout must be exactly the candidate, with no modified tracked files.
gate_require_queue_at() {
    [ "$(git -C "${QUEUE}" rev-parse HEAD)" = "$1" ] || gate_fail "queue HEAD is not the candidate $2"
    [ -z "$(git -C "${QUEUE}" status --porcelain --untracked-files=no)" ] || gate_fail "queue checkout has modified tracked files $2"
}

# Run the full gate on the candidate in the queue worktree. $1 = candidate sha,
# $2 = base sha for the loader checks; further arguments go to rust_gate.sh.
gate_run_full() {
    local candidate="$1" base="$2"; shift 2
    gate_step "full gate on ${candidate}"
    gate_require_queue_at "${candidate}" "before the gate"
    GATE_LOG_DIR="${LOG_DIR}" GATE_RUN_ID="${RUN_ID}" GATE_STATE_DIR="${QUEUE_STATE_DIR}" \
        "${RUST_GATE_CMD}" --root "${QUEUE}" --base "${base}" "$@" "${candidate}" 9>&-
    local rc=$?
    [ "${rc}" -eq 0 ] || gate_fail "the gate failed on ${candidate} (exit ${rc}); see ${RUN_LOG}"
    gate_require_queue_at "${candidate}" "after the gate"
}

# gate-check, fast-forward and mark-merged, in that order and under the lock.
# $1 = candidate sha, $2 = tested base sha, $3 = description, $4 = task id or "".
# Exit 3 when the merge landed but the DB and integration disagree.
gate_check_merge_and_mark() {
    local candidate="$1" base="$2" what="$3" task="$4" integ_head message
    gate_step "portdb gate-check on the candidate"
    gate_require_queue_at "${candidate}" "before gate-check"
    portdb gate-check --root "${QUEUE}" 9>&-
    local rc=$?
    [ "${rc}" -eq 0 ] || gate_fail "gate-check refused the merge (exit ${rc}): ABORT raised or unsafe registry not approved"

    gate_step "fast-forwarding ${INTEG_BRANCH} to ${candidate}"
    [ "$(git -C "${INTEG}" symbolic-ref -q HEAD)" = "refs/heads/${INTEG_BRANCH}" ] || gate_fail "${INTEG} no longer has ${INTEG_BRANCH} checked out"
    [ "$(git -C "${INTEG}" rev-parse HEAD)" = "${base}" ] || gate_fail "${INTEG_BRANCH} is no longer at the tested base ${base}"
    gate_is_clean "${INTEG}" || gate_fail "integration worktree ${INTEG} became dirty before the fast-forward"
    echo "${what} ${candidate} ff from ${base}" > "${PENDING_FILE}" || gate_fail "cannot write ${PENDING_FILE}"
    if ! git -C "${INTEG}" merge --ff-only "${candidate}" 9>&-; then
        rm -f "${PENDING_FILE}"
        gate_fail "fast-forward refused; ${INTEG_BRANCH} moved or the candidate does not descend from it"
    fi
    integ_head="$(git -C "${INTEG}" rev-parse HEAD)"
    if [ "${integ_head}" != "${candidate}" ]; then
        echo "integration HEAD ${integ_head} is not the candidate ${candidate} after the fast-forward" > "${HALT_FILE}"
        gate_fail "integration HEAD ${integ_head} != candidate ${candidate}; merges halted"
    fi
    echo "merged: ${INTEG_BRANCH} is now ${integ_head}"

    gate_step "portdb unsafe mark-merged"
    if ! portdb unsafe mark-merged --root "${INTEG}" --commit "${integ_head}" 9>&-; then
        message="mark-merged failed after merging ${what} at ${integ_head}: integration and the unsafe registry disagree"
        echo "ALERT: ${message}" >&2
        echo "${message}" > "${HALT_FILE}"
        if [ -n "${task}" ]; then
            portdb blocker add "${message}" --task "${task}" --assignee claude-coordinator 9>&-
        else
            portdb blocker add "${message}" --assignee claude-coordinator 9>&-
        fi
        "${MC_BIN}" event --who "rust-merge-queue" "ALERT: ${message}; merges halted" 9>&- \
            || echo "(mc alert could not be posted; the blocker and ${HALT_FILE} are the record)" >&2
        gate_report_flaky_tests "${integ_head}" "${task}"  # the merge stands, so its flakes still need a record
        exit 3
    fi
    rm -f "${PENDING_FILE}"
}

# A test that failed once and then passed its confirmation runs still merges,
# but the coordinator hears about it: intermittent failures are where races
# hide. $1 = merged sha, $2 = task id (empty for a mainline sync).
gate_report_flaky_tests() {
    local merged="$1" task="$2" flaky_file="${LOG_DIR}/${RUN_ID}.flaky.txt" names message
    [ -s "${flaky_file}" ] || return 0
    names="$(tr '\n' ' ' < "${flaky_file}" | sed 's/ *$//')"
    message="flaky host test(s) ${names} at candidate ${merged} (failed once, passed the solo confirmation runs); logs ${LOG_DIR}/${RUN_ID}.test.*"
    echo "FLAKY: ${message}"
    if [ -n "${task}" ]; then
        portdb blocker add "${message}" --task "${task}" --assignee claude-coordinator 9>&-
    else
        portdb blocker add "${message}" --assignee claude-coordinator 9>&-
    fi || echo "(could not file the flaky-test blocker: ${message})" >&2
}

# Record a passed gate step in the step cache, unless it passed only with flaky
# tests: that pass must not be reused, so the next run sees the test again.
# $1 = cache file, $2 = step key, $3 = seconds taken, $4 = file listing the
# flaky test names (empty or missing for a clean pass).
gate_cache_step_pass() {
    local cache_file="$1" key="$2" seconds="$3" flaky_names="$4"
    if [ -s "${flaky_names}" ]; then
        echo "  (${key} passed with flaky tests: $(tr '\n' ' ' < "${flaky_names}" | sed 's/ *$//'); not cached)"
        return 0
    fi
    printf 'PASS %s %ss %s\n' "${key}" "${seconds}" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "${cache_file}"
}

# Print the files changed between $1 and $2 that match the review path list,
# one per line. Fails the run if the list cannot be read: without it no change
# could be shown to be safe to merge without a receipt.
gate_sensitive_paths() {
    local base="$1" candidate="$2" patterns
    [ -r "${REVIEW_PATHS_FILE}" ] || gate_fail "cannot read the review path list ${REVIEW_PATHS_FILE}"
    patterns="$(grep -vE '^[[:space:]]*(#|$)' "${REVIEW_PATHS_FILE}")"
    [ -n "${patterns}" ] || gate_fail "the review path list ${REVIEW_PATHS_FILE} has no patterns"
    local changed
    # --no-renames lists both sides of a move: with rename detection only the new
    # name is printed, so moving a memory file out of its directory would hide it.
    changed="$(git -C "${QUEUE}" diff --no-renames --name-only "${base}" "${candidate}" 9>&-)" || gate_fail "cannot list the files changed in ${base}..${candidate}"
    printf '%s\n' "${changed}" | grep -E -f <(printf '%s\n' "${patterns}")
    # grep: 0 matches found, 1 none, 2 a bad pattern, which must not read as "nothing sensitive".
    [ "$?" -le 1 ] || gate_fail "the review path list ${REVIEW_PATHS_FILE} has an invalid pattern"
}

# Print the files changed between $1 and $2 that lie in a parity test which
# declares deviations from the C++ at either end (#118). A declared deviation is
# a decision to differ from the C++ that golden replay then accepts, so adding,
# editing or dropping one always needs a receipt. A file directly in
# src/tests/rust_parity/ counts as declaring. --no-renames keeps the old paths of
# a declaring test moved to a new directory in the list. Fails the run if a tree
# cannot be scanned.
gate_deviation_paths() {
    local base="$1" candidate="$2" declaring changed
    declaring="$( { python3 "${PARITY_DEVIATIONS_TOOL}" --git "${QUEUE}" --rev "${base}" \
                    && python3 "${PARITY_DEVIATIONS_TOOL}" --git "${QUEUE}" --rev "${candidate}"; } 9>&-)" \
        || gate_fail "cannot scan ${base} and ${candidate} for declared parity deviations"
    [ -n "${declaring}" ] || return 0
    changed="$(git -C "${QUEUE}" diff --no-renames --name-only "${base}" "${candidate}" 9>&-)" || gate_fail "cannot list the files changed in ${base}..${candidate}"
    # Each entry is a test directory or a loose file directly in src/tests/rust_parity/. Names
    # are fixed strings, so compare them and their prefixes rather than build patterns.
    local path entry
    while IFS= read -r path; do
        while IFS= read -r entry; do
            case "${path}" in "${entry}" | "${entry}"/*) echo "${path}"; break ;; esac
        done <<< "${declaring}"
    done <<< "${changed}"
    return 0
}

# Why a change needs a per-task receipt, or nothing when it may merge on the
# gate alone. $1 = task tier, $2 = newline-separated sensitive paths, $3 =
# newline-separated paths in parity tests that declare deviations. A declared
# deviation needs a receipt whatever the tier.
gate_receipt_reason() {
    local tier="$1" sensitive="$2" deviating="${3:-}" count
    if [ -n "${deviating}" ]; then
        count="$(printf '%s\n' "${deviating}" | wc -l)"
        echo "declared parity deviations: ${count} path(s) in a test that declares them, e.g. $(printf '%s\n' "${deviating}" | head -1)"
        return
    fi
    case " ${RECEIPT_TIERS} " in *" ${tier} "*) echo "tier ${tier}"; return ;; esac
    case " ${BULK_REVIEW_TIERS} " in
        *" ${tier} "*) ;;
        *) echo "unknown tier '${tier}'"; return ;;
    esac
    if [ -n "${sensitive}" ]; then
        count="$(printf '%s\n' "${sensitive}" | wc -l)"
        echo "touches ${count} review-list path(s), e.g. $(printf '%s\n' "${sensitive}" | head -1)"
    fi
}

# Record a merge that went in on the gate alone, for the bulk reviewer, who
# reads the ledger as ranges. The merge stands either way, so a failed write
# becomes a coordinator blocker, not a refusal.
gate_record_bulk_review() {  # <task> <tier> <base> <merged>
    local line
    line="$(date -u +%Y-%m-%dT%H:%M:%SZ) task=#$1 tier=$2 author=${PORTDB_AGENT} range=$3..$4"
    if ! { mkdir -p "$(dirname "${REVIEW_LEDGER}")" && echo "${line}" >> "${REVIEW_LEDGER}"; }; then
        portdb blocker add "could not record ${line} in ${REVIEW_LEDGER}" --task "$1" --assignee claude-coordinator 9>&- || true
        return 0
    fi
    echo "awaiting bulk review: ${line} (${REVIEW_LEDGER})"
}

# Every commit in a task merge names that task in a Port-Task: #N trailer, so
# the integration history maps back to tasks (and the bulk reviewer can tell
# whose work a range holds). $1 = repository, $2 = task id, $3 = revision range.
PORT_TASK_TRAILER="Port-Task"
gate_require_port_task() {  # <repository> <range> <task id>...
    local repository="$1" range="$2" commit values missing="" task wanted_pattern named
    shift 2
    wanted_pattern="$(printf '#%s\n' "$@")"
    named="$(printf '#%s, ' "$@")"; named="${named%, }"
    for commit in $(git -C "${repository}" rev-list "${range}" 9>&-); do
        values="$(git -C "${repository}" log -1 --format="%(trailers:key=${PORT_TASK_TRAILER},valueonly,separator=%x2C)" "${commit}" 9>&-)"
        # One trailer may list several tasks: "#12, #13". Any one of the merged tasks will do.
        printf '%s\n' "${values}" | tr ', ' '\n\n' | grep -qxF -f <(printf '%s\n' "${wanted_pattern}") \
            || missing="${missing}$(git -C "${repository}" log -1 --format='%h %s' "${commit}" 9>&-)"$'\n'
    done
    [ -z "${missing}" ] && return 0
    echo "Commits without a '${PORT_TASK_TRAILER}:' trailer naming ${named}:" >&2
    printf '%s' "${missing}" >&2
    echo "Fix (with the Brook Agent identity exported in the same command):" \
         "git rebase --exec 'git commit --amend --no-edit --trailer \"${PORT_TASK_TRAILER}: #$1\"' <base>" >&2
    if [ "$#" -eq 1 ]; then
        gate_fail "every commit merged for task #$1 must carry '${PORT_TASK_TRAILER}: #$1'"
    fi
    gate_fail "every commit merged for tasks ${named} must name one of them in '${PORT_TASK_TRAILER}:'"
}

# The merge rules (this library, the review path list) must be the merged ones:
# run from any other copy, a branch could merge itself under its own rules.
gate_require_integration_copy() {
    [ "${GATE_ALLOW_ANY_SCRIPT_COPY:-}" = "1" ] && return 0
    [ "$(realpath "${SCRIPT_DIR}")" = "$(realpath "${INTEG}/scripts" 2>/dev/null)" ] \
        || gate_fail "run the merge scripts from the integration worktree (${INTEG}/scripts), not ${SCRIPT_DIR}"
}
