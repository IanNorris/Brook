#!/usr/bin/env bash
#
# rust_gate_ctest.sh -- the gate's host-test run, separated from the build so
# its flake/regression rule has its own controls (test_rust_gate_ctest.py).
#
# Usage: scripts/rust_gate_ctest.sh <ctest dir> <log dir> <run id> [ctest selection...]
#   e.g. rust_gate_ctest.sh build/release/host_tests gate-logs 20261215T1900Z -LE stress
#
# Runs the selected tests once in full. If any fail, reruns only the failures
# once: a test that passes on the rerun is FLAKY (reported, not a failure),
# one that fails again is a REGRESSION. Each failing test's section of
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
flock "${BUILD_LOCK}" ctest --test-dir "${TEST_DIR}" --rerun-failed --output-on-failure \
    -j"${JOBS}" --timeout "${TIMEOUT_SECONDS}" > "${RERUN}" 2>&1
rc=$?
grep -qE "${SUMMARY_PATTERN}" "${RERUN}" || { echo "the rerun printed no summary (exit ${rc}); see ${RERUN}"; exit 1; }
again="$(failed_test_names "${RERUN}")"
# shellcheck disable=SC2086
[ -z "${again}" ] || save_test_output rerun ${again}
flaky="$(comm -23 <(echo "${failures}") <(echo "${again}"))"
echo "${flaky}" | sed '/^$/d' > "${LOG_DIR}/${RUN_ID}.flaky.txt"
[ -z "${flaky}" ] || echo "FLAKY (failed once, passed on the rerun): $(words <<< "${flaky}")"
if [ "${rc}" -ne 0 ]; then
    echo "REGRESSION (failed twice): $(words <<< "${again:-<the rerun failed without naming a test>}")"
    echo "verbose output: ${LOG_DIR}/${RUN_ID}.test.<name>.{first,rerun}.log and ${RERUN}"
    exit 1
fi
exit 0
