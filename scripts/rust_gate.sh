#!/usr/bin/env bash
#
# rust_gate.sh -- the Rust port gate: every check a change must pass before it
# merges into rust/integration, run on one exact commit. The merge flow
# (scripts/rust_merge_queue.sh) runs it on each rebased candidate; authors can
# run it on their own branch first. See docs/brook/rust-gate.md.
#
# Usage: scripts/rust_gate.sh [--quick] [--root DIR] [--base SHA] [--mainline-merge] <sha>
#   --quick           only the Cargo and policy steps (fmt, clippy, cargo test,
#                     policy, coverage, interface header, unsafe registry)
#   --root DIR        checkout to gate (default: the current repository); it
#                     must be at <sha> and clean
#   --base SHA        what the loader checks and the networking test compare
#                     against (default: merge-base of <sha> and rust/integration)
#   --mainline-merge  a coordinator merge of the C++ mainline: the loader
#                     closure and loader hash rules do not apply
#
# Results are cached per tree in ${GATE_STATE_DIR:-build/rust-gate}/<tree sha>.txt:
# a step that passed on an identical tree is skipped. The unsafe-registry step
# always runs, because the port DB can change while the tree does not. Build
# directories carry a stamp of the tree they were built from, and a step that
# needs build output rebuilds first whenever the stamp differs.
#
# Host tests run once in full; failing tests are rerun once. A test that passes
# on the rerun is reported as FLAKY and does not fail the gate; one that fails
# twice does. The verbose output of every failing test goes to the log dir.
#
# Exit codes: 0 pass, 1 a step failed, 2 usage.
# Environment: GATE_LOG_DIR, GATE_RUN_ID, GATE_STATE_DIR, GATE_MIN_AVAILABLE_GB
# (default 8), GATE_MEMORY_WAIT_SECONDS (default 3600), GATE_NO_NIX, PORTDB_TOOL.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_ROOT="${GATE_BUILD_ROOT:-/data/Programming/Codex/Brook/build}"
BUILD_LOCK="/tmp/brook-build.lock"
QEMU_LOCK="/tmp/brook-qemu.lock"
JOBS=8
GUEST_MEMORY="8G"
MIN_AVAILABLE_GB="${GATE_MIN_AVAILABLE_GB:-8}"
MEMORY_WAIT_SECONDS="${GATE_MEMORY_WAIT_SECONDS:-3600}"
MEMORY_POLL_SECONDS=30
CTEST_TIMEOUT_SECONDS=600
STATE_DIR="${GATE_STATE_DIR:-${BUILD_ROOT}/rust-gate}"
LOG_DIR="${GATE_LOG_DIR:-/data/Programming/Brook/notes/rust-port/gate-logs}"
PORTDB_TOOL="${PORTDB_TOOL:-/data/Programming/Brook/notes/rust-port/portdb.py}"
STRAY_DISK_IMAGE="brook_tmp_disk.img"
BUILD_STAMP_NAME=".rust-gate-tree"
# Paths whose change makes the gate also run the QEMU networking scenario.
NETWORK_PATHS='^(src/kernel/src/(net|tcp|arp_|loopback_|netlink|socket_|syscall_socket|syscall_netlink|syscall_unix_socket)|src/drivers/(e1000|virtio_net)/|rust/[^/]+/src/.*[Nn]et)'

usage() {
    sed -n '/^# Usage:/,/^# Exit codes/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

QUICK=0
MAINLINE_MERGE=0
ROOT=""
BASE=""
SHA=""
ORIGINAL_ARGUMENTS=("$@")
while [ "$#" -gt 0 ]; do
    case "$1" in
        --quick) QUICK=1 ;;
        --mainline-merge) MAINLINE_MERGE=1 ;;
        --root) [ "$#" -ge 2 ] || usage; ROOT="$2"; shift ;;
        --root=*) ROOT="${1#--root=}" ;;
        --base) [ "$#" -ge 2 ] || usage; BASE="$2"; shift ;;
        --base=*) BASE="${1#--base=}" ;;
        -h|--help) usage ;;
        -*) echo "unknown option $1" >&2; usage ;;
        *) [ -z "${SHA}" ] || usage; SHA="$1" ;;
    esac
    shift
done
[ -n "${SHA}" ] || usage
ROOT="$(cd "${ROOT:-.}" && git rev-parse --show-toplevel 2>/dev/null)" || { echo "--root is not a git checkout" >&2; exit 2; }

# The build, cargo-llvm-cov and QEMU need the checkout's own pinned dev shell.
if [ -z "${IN_NIX_SHELL:-}" ] && [ -z "${GATE_NO_NIX:-}" ]; then
    exec nix-shell "${ROOT}/shell.nix" --run "$(printf '%q ' "$0" "${ORIGINAL_ARGUMENTS[@]}")"
fi

export LC_ALL=C
unset WAYLAND_DISPLAY DISPLAY XDG_CONFIG_DIRS
export CMAKE_BUILD_PARALLEL_LEVEL="${JOBS}"

fail_usage() { echo "rust_gate: $*" >&2; exit 2; }
SHA="$(git -C "${ROOT}" rev-parse --verify -q "${SHA}^{commit}")" || fail_usage "unknown commit"
TREE="$(git -C "${ROOT}" rev-parse "${SHA}^{tree}")"
if [ -z "${BASE}" ]; then
    BASE="$(git -C "${ROOT}" merge-base "${SHA}" rust/integration 2>/dev/null)" \
        || fail_usage "no merge-base with rust/integration; pass --base"
fi
BASE="$(git -C "${ROOT}" rev-parse --verify -q "${BASE}^{commit}")" || fail_usage "unknown --base"
RUN_ID="${GATE_RUN_ID:-$(date -u +%Y%m%dT%H%M%SZ)-gate-${SHA:0:12}}"
mkdir -p "${LOG_DIR}" "${STATE_DIR}" || fail_usage "cannot create ${LOG_DIR} or ${STATE_DIR}"
CACHE_FILE="${STATE_DIR}/${TREE}.txt"
GATE_STARTED=$(date +%s)
FAILED_STEPS=()
FLAKY_TESTS=""

echo "rust_gate: sha ${SHA} tree ${TREE} base ${BASE} root ${ROOT}"
echo "rust_gate: mode $([ "${QUICK}" -eq 1 ] && echo quick || echo full)$([ "${MAINLINE_MERGE}" -eq 1 ] && echo ', mainline merge'); cache ${CACHE_FILE}; logs ${LOG_DIR}/${RUN_ID}.*"

# --- The checkout must be exactly <sha> and clean ---
[ "$(git -C "${ROOT}" rev-parse HEAD)" = "${SHA}" ] || fail_usage "${ROOT} is at $(git -C "${ROOT}" rev-parse --short HEAD), not ${SHA:0:12}"
DIRTY="$(git -C "${ROOT}" status --porcelain | grep -vxF "?? ${STRAY_DISK_IMAGE}")"
if [ -n "${DIRTY}" ]; then
    echo "${DIRTY}" >&2
    echo "rust_gate: FAIL: ${ROOT} has uncommitted changes; the gate only tests committed trees" >&2
    exit 1
fi
[ ! -e "${ROOT}/${STRAY_DISK_IMAGE}" ] || echo "(ignoring stray ${STRAY_DISK_IMAGE}: scratch disk from an older run-qemu.sh)"

# --- Memory: the build plus an 8 GB guest must fit ---
wait_for_memory() {
    local waited=0 available
    while :; do
        available="$(free -g | awk '/^Mem:/{print $7}')"
        [ "${available:-0}" -ge "${MIN_AVAILABLE_GB}" ] && return 0
        [ "${waited}" -lt "${MEMORY_WAIT_SECONDS}" ] || {
            echo "rust_gate: FAIL: only ${available:-0} GB available after waiting ${waited}s; need ${MIN_AVAILABLE_GB} GB" >&2
            exit 1
        }
        echo "rust_gate: ${available:-0} GB available, need ${MIN_AVAILABLE_GB} GB; waiting"
        sleep "${MEMORY_POLL_SECONDS}"
        waited=$((waited + MEMORY_POLL_SECONDS))
    done
}

# --- Step runner and cache ---
cached() { [ -f "${CACHE_FILE}" ] && awk -v key="$1" '$1 == "PASS" && $2 == key { found = 1 } END { exit !found }' "${CACHE_FILE}"; }
record_pass() { printf 'PASS %s %ss %s\n' "$1" "$2" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "${CACHE_FILE}"; }

# run_step <name> <cache key or "-" for never cached> <command...>
# Runs in the checkout with its output in ${LOG_DIR}/${RUN_ID}.<name>.log.
run_step() {
    local name="$1" key="$2" log started rc seconds; shift 2
    if [ "${key}" != "-" ] && cached "${key}"; then
        echo "  ${name}: cached PASS"
        return 0
    fi
    log="${LOG_DIR}/${RUN_ID}.${name}.log"
    started=$(date +%s)
    echo "==> ${name}"
    ( cd "${ROOT}" && "$@" ) > "${log}" 2>&1
    rc=$?
    seconds=$(( $(date +%s) - started ))
    if [ "${rc}" -eq 0 ]; then
        echo "  ${name}: PASS (${seconds}s)"
        [ "${key}" = "-" ] || record_pass "${key}" "${seconds}"
        return 0
    fi
    echo "  ${name}: FAIL (exit ${rc}, ${seconds}s); log ${log}"
    tail -40 "${log}" | sed 's/^/    | /'
    FAILED_STEPS+=("${name}")
    return 1
}

# --- Cargo and policy steps (the --quick set) ---
# Offline and locked go right after the subcommand, before any `--` that
# starts the tool's own arguments.
cargo_in_workspace() { local subcommand="$1"; shift; ( cd rust && "${BROOK_CARGO:-cargo}" "${subcommand}" --offline --locked "$@" ); }
step_fmt() { ( cd rust && "${BROOK_CARGO:-cargo}" fmt --check ); }
step_clippy_host() { cargo_in_workspace clippy --workspace --all-targets -- -D warnings; }
step_clippy_kernel() { cargo_in_workspace clippy -p brook_kernel --target x86_64-unknown-none --profile kernel-release -- -D warnings; }
step_clippy_loader() { cargo_in_workspace clippy -p brook_loader --target x86_64-unknown-uefi -- -D warnings; }
step_cargo_test() { cargo_in_workspace test --workspace; }
step_policy() { python3 scripts/check_rust_policy.py --root "${ROOT}"; }
step_coverage() { bash scripts/check_rust_coverage.sh; }
step_interface_header() { bash scripts/check_rust_interface_header.sh; }
step_unsafe_registry() {
    python3 scripts/check_rust_unsafe_registry.py --root "${ROOT}" --portdb "${PORTDB_TOOL}" --agent "${PORTDB_AGENT:-rust-gate}"
}

# --- Loader (PCR4) checks ---
step_loader_closure() { python3 scripts/check_loader_closure.py --root "${ROOT}" --diff "${BASE}"; }
LOADER_NOT_REPRODUCIBLE_EXIT=4
step_loader_hash() {
    bash scripts/check_loader_hash.sh --base "${BASE}" "${SHA}"
    local rc=$?
    if [ "${rc}" -eq "${LOADER_NOT_REPRODUCIBLE_EXIT}" ] && [ -n "${PORTDB_AGENT:-}" ]; then
        # Not this change's fault: the loaders stopped building reproducibly.
        python3 "${PORTDB_TOOL}" --agent "${PORTDB_AGENT}" blocker add \
            "loader determinism control failed at ${SHA} (base ${BASE})" --assignee claude-coordinator
    fi
    return "${rc}"
}

# --- Builds; each leaves a stamp naming the tree it built ---
stamp_of() { cat "${ROOT}/build/$1/${BUILD_STAMP_NAME}" 2>/dev/null; }
write_stamp() { mkdir -p "${ROOT}/build/$1" && echo "${TREE}" > "${ROOT}/build/$1/${BUILD_STAMP_NAME}"; }
step_release_build() {
    rm -f "build/release/${BUILD_STAMP_NAME}"
    flock "${BUILD_LOCK}" env BROOK_SKIP_HOST_TESTS=1 scripts/build.sh Release && write_stamp release
}
step_debug_link() {
    # Debug-only link breaks (#68, #76) slipped past a Release-only gate; link, never boot.
    rm -f "build/debug/${BUILD_STAMP_NAME}"
    flock "${BUILD_LOCK}" bash -c 'cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -G Ninja >/dev/null && cmake --build build/debug --target kernel' \
        && write_stamp debug
}
step_panic_hook_build() {
    rm -f "build/rust-panic-hook/${BUILD_STAMP_NAME}"
    flock "${BUILD_LOCK}" bash -c 'cmake -S . -B build/rust-panic-hook -DCMAKE_BUILD_TYPE=Release -DBROOK_RUST_PANIC_TEST_HOOK=ON -G Ninja >/dev/null && cmake --build build/rust-panic-hook' \
        && write_stamp rust-panic-hook
}
# A consumer of build output rebuilds whenever the directory holds another tree,
# even if the build step itself is cached (the warm queue worktree builds many trees).
ensure_built() {  # <build dir name> <step name> <step function>
    [ "$(stamp_of "$1")" = "${TREE}" ] && return 0
    echo "  ($1 holds another tree; rebuilding for ${TREE:0:12})"
    run_step "$2" - "$3"
}

# --- Host tests: one full run, then one rerun of the failures ---
HOST_TESTS_DIR="build/release/host_tests"
# Copy the LastTest.log section of each named test into its own log file.
save_test_output() {  # <LastTest.log> <suffix> <names...>
    local source="$1" suffix="$2" name; shift 2
    for name in "$@"; do
        awk -v name="${name}" '
            /^[0-9]+\/[0-9]+ Testing: / { keep = ($0 ~ (" Testing: " name "$")) }
            keep' "${source}" > "${LOG_DIR}/${RUN_ID}.test.${name}.${suffix}.log"
    done
}
failed_test_names() { sed -n '/^The following tests FAILED:/,$p' "$1" | sed -nE 's/^[[:space:]]*[0-9]+ - (.+) \(([^)]*)\).*$/\1/p' | sort -u; }
step_host_tests() {
    local first="${LOG_DIR}/${RUN_ID}.ctest-first.log" rerun="${LOG_DIR}/${RUN_ID}.ctest-rerun.log" rc failures again flaky
    flock "${BUILD_LOCK}" bash -c "cmake -S src/tests/host -B ${HOST_TESTS_DIR} -G Ninja -DCMAKE_CXX_COMPILER=\"\${HOST_CXX:-c++}\" -DCMAKE_C_COMPILER=\"\${HOST_CC:-cc}\" -DCMAKE_BUILD_TYPE=Release -DBROOK_ROOT=\"\$PWD\" >/dev/null && ninja -C ${HOST_TESTS_DIR} -j${JOBS}" \
        || { echo "host test build failed"; return 1; }
    flock "${BUILD_LOCK}" ctest --test-dir "${HOST_TESTS_DIR}" -LE stress -j"${JOBS}" --timeout "${CTEST_TIMEOUT_SECONDS}" > "${first}" 2>&1
    rc=$?
    tail -30 "${first}"
    grep -qE '^[0-9]+% tests passed, [0-9]+ tests failed out of [0-9]+$' "${first}" \
        || { echo "ctest printed no summary (exit ${rc}); see ${first}"; return 1; }
    [ "${rc}" -eq 0 ] && return 0
    failures="$(failed_test_names "${first}")"
    [ -n "${failures}" ] || { echo "ctest exited ${rc} but named no failing test; see ${first}"; return 1; }
    # shellcheck disable=SC2086 # one test name per word
    save_test_output "${HOST_TESTS_DIR}/Testing/Temporary/LastTest.log" first ${failures}
    echo "rerunning the failures once: $(echo ${failures})"
    flock "${BUILD_LOCK}" ctest --test-dir "${HOST_TESTS_DIR}" --rerun-failed --output-on-failure \
        -j"${JOBS}" --timeout "${CTEST_TIMEOUT_SECONDS}" > "${rerun}" 2>&1
    rc=$?
    again="$(failed_test_names "${rerun}")"
    # shellcheck disable=SC2086
    [ -z "${again}" ] || save_test_output "${HOST_TESTS_DIR}/Testing/Temporary/LastTest.log" rerun ${again}
    flaky="$(comm -23 <(echo "${failures}") <(echo "${again}"))"
    [ -z "${flaky}" ] || echo "FLAKY (failed once, passed on the rerun): $(echo ${flaky})"
    echo "${flaky}" > "${LOG_DIR}/${RUN_ID}.flaky.txt"
    if [ "${rc}" -ne 0 ]; then
        echo "REGRESSION (failed twice): $(echo ${again:-<ctest failed without naming a test>})"
        echo "verbose output: ${LOG_DIR}/${RUN_ID}.test.<name>.{first,rerun}.log and ${rerun}"
        return 1
    fi
}

# --- QEMU smokes: one guest at a time, 8 GB ---
smoke() {  # <scenario> [build dir name under build/]
    local build_override=()
    [ -z "${2:-}" ] || build_override=("BROOK_BUILD_DIR=${ROOT}/build/$2")
    env BROOK_MEMORY="${GUEST_MEMORY}" BROOK_INITRD_KIB="${GATE_INITRD_KIB:-16384}" "${build_override[@]}" \
        flock "${QEMU_LOCK}" scripts/smoke-test.sh --release --scenario="$1"
}
step_smoke_boot() { smoke boot; }
step_smoke_net() { smoke net; }
step_smoke_rust_panic() { smoke rust-panic rust-panic-hook; }

finish() {
    local seconds=$(( $(date +%s) - GATE_STARTED ))
    echo
    if [ "${#FAILED_STEPS[@]}" -gt 0 ]; then
        echo "rust_gate: FAIL ${SHA} after ${seconds}s: ${FAILED_STEPS[*]}"
        exit 1
    fi
    echo "rust_gate: PASS ${SHA} (tree ${TREE}) in ${seconds}s$([ -n "${FLAKY_TESTS}" ] && echo "; flaky: ${FLAKY_TESTS}")"
    exit 0
}

wait_for_memory

# Cheap Cargo and policy steps all run, so one pass reports every finding.
run_step fmt fmt step_fmt
run_step clippy-host clippy-host step_clippy_host
run_step clippy-kernel clippy-kernel step_clippy_kernel
run_step clippy-loader clippy-loader step_clippy_loader
run_step cargo-test cargo-test step_cargo_test
run_step policy policy step_policy
run_step coverage coverage step_coverage
run_step interface-header interface-header step_interface_header
run_step unsafe-registry - step_unsafe_registry
[ "${QUICK}" -eq 1 ] && finish
[ "${#FAILED_STEPS[@]}" -eq 0 ] || finish

# Expensive steps stop at the first failure.
if [ "${MAINLINE_MERGE}" -eq 0 ]; then
    run_step loader-closure "loader-closure@${BASE}" step_loader_closure || finish
    run_step loader-hash "loader-hash@${BASE}" step_loader_hash || finish
else
    echo "  loader-closure, loader-hash: not applied to a mainline merge"
fi
run_step release-build release-build step_release_build || finish
run_step debug-link debug-link step_debug_link || finish
run_step panic-hook-build panic-hook-build step_panic_hook_build || finish
if ! cached host-tests; then
    ensure_built release release-build step_release_build || finish
fi
run_step host-tests host-tests step_host_tests || finish
[ -f "${LOG_DIR}/${RUN_ID}.flaky.txt" ] && FLAKY_TESTS="$(tr '\n' ' ' < "${LOG_DIR}/${RUN_ID}.flaky.txt" | sed 's/ *$//')"
if ! cached smoke-boot; then
    ensure_built release release-build step_release_build || finish
fi
run_step smoke-boot smoke-boot step_smoke_boot || finish
if git -C "${ROOT}" diff --name-only "${BASE}" "${SHA}" | grep -qE "${NETWORK_PATHS}"; then
    if ! cached smoke-net; then
        ensure_built release release-build step_release_build || finish
    fi
    run_step smoke-net smoke-net step_smoke_net || finish
else
    echo "  smoke-net: no networking change since ${BASE:0:12}; skipped"
fi
if ! cached smoke-rust-panic; then
    ensure_built rust-panic-hook panic-hook-build step_panic_hook_build || finish
fi
run_step smoke-rust-panic smoke-rust-panic step_smoke_rust_panic || finish
finish
