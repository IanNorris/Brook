#!/usr/bin/env bash
#
# rust_gate_ctest.sh -- the gate's host-test run, separated from the build so
# its flake/regression rule has its own controls (test_rust_gate_ctest.py).
#
# Usage: scripts/rust_gate_ctest.sh <ctest dir> <log dir> <run id> [ctest selection...]
#   e.g. rust_gate_ctest.sh build/release/host_tests gate-logs 20261215T1900Z -LE stress
#
# Runs the selected tests once in full. If any fail, reruns only the failures
# once. A test that fails again is a REGRESSION. A test that passes on the
# rerun must then pass FLAKY_CONFIRM_RUNS (5) further solo runs: any failure
# there is a REGRESSION too, since one quiet rerun lets a race that fails 30%
# of runs through 91% of the time. A test that passes them all is FLAKY: the
# run passes, but the name goes to <run id>.flaky.txt for the caller to report. Each failing test's section of
# LastTest.log is kept as <log dir>/<run id>.test.<name>.{first,rerun}.log, the
# two ctest outputs as <run id>.ctest-{first,rerun}.log, and the flaky names in
# <run id>.flaky.txt.
#
# Exit codes: 0 all passed (possibly after a rerun), 1 a regression or an
# unreadable ctest run, 2 usage. Environment: GATE_JOBS (8),
# GATE_CTEST_TIMEOUT_SECONDS (600), GATE_BUILD_LOCK (/tmp/brook-build.lock).

set -uo pipefail

if [ "$#" -lt 3 ]; then
    sed -n '/^# Usage:/,/^# Exit codes/p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
TEST_DIR="$1" LOG_DIR="$2" RUN_ID="$3"
shift 3
JOBS="${GATE_JOBS:-8}"
TIMEOUT_SECONDS="${GATE_CTEST_TIMEOUT_SECONDS:-600}"
# ctest shares the build lock so it never competes with a build for the CPUs.
BUILD_LOCK="${GATE_BUILD_LOCK:-/tmp/brook-build.lock}"
FIRST="${LOG_DIR}/${RUN_ID}.ctest-first.log"
RERUN="${LOG_DIR}/${RUN_ID}.ctest-rerun.log"
LAST_TEST_LOG="${TEST_DIR}/Testing/Temporary/LastTest.log"
FLAKY_CONFIRM_RUNS=5
SUMMARY_PATTERN='^[0-9]+% tests passed, [0-9]+ tests failed out of [0-9]+$'
mkdir -p "${LOG_DIR}" || exit 2

failed_test_names() {
    sed -n '/^The following tests FAILED:/,$p' "$1" | sed -nE 's/^[[:space:]]*[0-9]+ - (.+) \(([^)]*)\).*$/\1/p' | sort -u
}
# Copy each named test's LastTest.log section (from its "N/M Testing: name"
# line to the next test's) into its own file.
save_test_output() {  # <suffix> <names...>
    local suffix="$1" name; shift
    for name in "$@"; do
        awk -v header="Testing: ${name}" '
            /^[0-9]+\/[0-9]+ Testing: / { keep = (substr($0, index($0, "Testing: ")) == header) }
            keep' "${LAST_TEST_LOG}" > "${LOG_DIR}/${RUN_ID}.test.${name}.${suffix}.log"
    done
}
words() { tr '\n' ' ' | sed 's/ *$//'; }
# An anchored ctest -R pattern for exactly the given names. Reruns go by name:
# `ctest --rerun-failed` replays the indices of a filtered run (-LE, -E) against
# the unfiltered list and so reruns the wrong tests.
exact_names_pattern() {  # <names...>
    local name alternatives=""
    for name in "$@"; do
        alternatives="${alternatives:+${alternatives}|}$(printf '%s' "${name}" | sed 's/[][\\.^$*+?(){}|]/\\&/g')"
    done
    printf '^(%s)$' "${alternatives}"
}

flock "${BUILD_LOCK}" ctest --test-dir "${TEST_DIR}" "$@" -j"${JOBS}" --timeout "${TIMEOUT_SECONDS}" > "${FIRST}" 2>&1
rc=$?
tail -30 "${FIRST}"
grep -qE "${SUMMARY_PATTERN}" "${FIRST}" || { echo "ctest printed no summary (exit ${rc}); see ${FIRST}"; exit 1; }
[ "${rc}" -eq 0 ] && exit 0
failures="$(failed_test_names "${FIRST}")"
[ -n "${failures}" ] || { echo "ctest exited ${rc} but named no failing test; see ${FIRST}"; exit 1; }
# shellcheck disable=SC2086 # one test name per word
save_test_output first ${failures}
echo "rerunning the failures once: $(words <<< "${failures}")"
# shellcheck disable=SC2086
flock "${BUILD_LOCK}" ctest --test-dir "${TEST_DIR}" -R "$(exact_names_pattern ${failures})" --output-on-failure \
    -j"${JOBS}" --timeout "${TIMEOUT_SECONDS}" > "${RERUN}" 2>&1
rc=$?
grep -qE "${SUMMARY_PATTERN}" "${RERUN}" || { echo "the rerun printed no summary (exit ${rc}); see ${RERUN}"; exit 1; }
again="$(failed_test_names "${RERUN}")"
# shellcheck disable=SC2086
[ -z "${again}" ] || save_test_output rerun ${again}
passed_rerun="$(comm -23 <(echo "${failures}") <(echo "${again}") | sed '/^$/d')"
# Each test that passed its rerun runs alone FLAKY_CONFIRM_RUNS more times.
flaky=""
for name in ${passed_rerun}; do
    confirm_log="${LOG_DIR}/${RUN_ID}.test.${name}.confirm.log"
    if flock "${BUILD_LOCK}" ctest --test-dir "${TEST_DIR}" -R "$(exact_names_pattern "${name}")" -j1 --output-on-failure \
            --repeat until-fail:"${FLAKY_CONFIRM_RUNS}" --timeout "${TIMEOUT_SECONDS}" > "${confirm_log}" 2>&1 \
       && grep -qE '^100% tests passed, 0 tests failed out of 1$' "${confirm_log}"; then
        flaky="${flaky}${name}"$'\n'
    else
        echo "${name} passed its rerun but failed a solo confirmation run; see ${confirm_log}"
        again="${again}"$'\n'"${name}"
        rc=1
    fi
done
again="$(echo "${again}" | sed '/^$/d' | sort -u)"
echo "${flaky}" | sed '/^$/d' > "${LOG_DIR}/${RUN_ID}.flaky.txt"
[ -z "${flaky}" ] || echo "FLAKY (failed once, then passed a rerun and ${FLAKY_CONFIRM_RUNS} solo runs): $(words <<< "${flaky}")"
if [ "${rc}" -ne 0 ]; then
    echo "REGRESSION (failed again on the rerun or a solo confirmation run): $(words <<< "${again:-<the rerun failed without naming a test>}")"
    echo "verbose output: ${LOG_DIR}/${RUN_ID}.test.<name>.{first,rerun}.log and ${RERUN}"
    exit 1
fi
exit 0
