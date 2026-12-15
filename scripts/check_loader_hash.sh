#!/usr/bin/env bash
# PCR4 guard 2 (Rust port, PLAN.md section 1.5): the shipping UEFI loaders
# built at a candidate commit must be byte-identical to the loaders built at
# its merge-base with rust/integration.
#
# Why: the loader is measured into PCR4 and TPM unlocks are sealed to it, so
# until M3 no Rust-port change may alter a single byte of a shipping loader.
# Guard 1 (check_loader_closure.py) checks the diff against the include
# closure; this guard checks the actual build output, which also catches a
# dependency the closure scan cannot see.
#
# Usage: scripts/check_loader_hash.sh [--base REF] [--control] <candidate>
#   --base REF   compare against REF instead of merge-base(candidate, rust/integration)
#   --control    rebuild the base twice even when it is cached (determinism control)
#   --check-manifests BASE_MANIFEST CANDIDATE_MANIFEST
#                validate two recorded manifests and compare them exactly as the
#                real check does, without building anything (known-bad controls:
#                src/tests/test_check_scripts/test_loader_hash.py)
#
# Both sides are built in one fixed scratch worktree path and one fixed build
# path, so path-dependent output (__FILE__, debug paths) is identical by
# construction. Whenever a base is built cold, it is built twice and the two
# results must match before it is cached: the check is meaningless unless
# the loaders are reproducible.
#
# Exit codes: 0 identical; 3 a loader differs; 4 the determinism control
# failed (raise a blocker for the coordinator); 5 a loader failed to build or
# an expected loader is missing (except accepted exception B1); 2 usage.
#
# Environment:
#   BROOK_LOADER_GATE_DIR  work and cache directory
#                          (default: <checkout parent>/rust-gate/loader when this
#                          checkout lives under a build/ directory, else
#                          <checkout>/build/rust-gate/loader)
#   BROOK_LOADER_GATE_JOBS parallel build jobs (default 8)
set -euo pipefail

ScriptDirectory="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CheckoutRoot="$(dirname "$ScriptDirectory")"
UsageExit=2
DifferExit=3
NotReproducibleExit=4
IntegrationBranch="rust/integration"
BuildJobs="${BROOK_LOADER_GATE_JOBS:-8}"

# The loaders need the pinned clang, lld-link and Pillow (bake_logo.py), so
# run inside this checkout's dev shell. The gate's shell, not the
# candidate's, builds both sides: the comparison is about sources, not
# toolchains.
if [[ -z "${IN_NIX_SHELL:-}" ]]; then
    exec nix-shell "$CheckoutRoot/shell.nix" --run "$(printf '%q ' "$0" "$@")"
fi

usage() {
    sed -n '/^# Usage:/,/^# Exit codes/p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit "$UsageExit"
}

BaseReference=""
ForceControl=0
Candidate=""
ManifestsOnly=0
BaseManifest=""
CandidateManifest=""
while (($#)); do
    case "$1" in
        --base) BaseReference="${2:?--base needs a ref}"; shift 2 ;;
        --control) ForceControl=1; shift ;;
        --check-manifests)
            ManifestsOnly=1
            BaseManifest="${2:?--check-manifests needs two manifests}"
            CandidateManifest="${3:?--check-manifests needs two manifests}"
            shift 3 ;;
        -h|--help) usage ;;
        -*) echo "unknown option $1" >&2; usage ;;
        *) [[ -z "$Candidate" ]] || usage; Candidate="$1"; shift ;;
    esac
done
(( ManifestsOnly )) || [[ -n "$Candidate" ]] || usage

if [[ -n "${BROOK_LOADER_GATE_DIR:-}" ]]; then
    GateDirectory="$BROOK_LOADER_GATE_DIR"
elif [[ "$(basename "$(dirname "$CheckoutRoot")")" == build ]]; then
    GateDirectory="$(dirname "$CheckoutRoot")/rust-gate/loader"
else
    GateDirectory="$CheckoutRoot/build/rust-gate/loader"
fi
SourceTree="$GateDirectory/source"
BuildTree="$GateDirectory/build"
CacheDirectory="$GateDirectory/cache"
mkdir -p "$GateDirectory" "$CacheDirectory"

git_repo() { git -C "$CheckoutRoot" "$@"; }

CandidateSha="" BaseSha=""
if (( ! ManifestsOnly )); then
    CandidateSha="$(git_repo rev-parse --verify "$Candidate^{commit}")" || {
        echo "cannot resolve candidate $Candidate" >&2; exit "$UsageExit"; }
    if [[ -n "$BaseReference" ]]; then
        BaseSha="$(git_repo rev-parse --verify "$BaseReference^{commit}")"
    else
        BaseSha="$(git_repo merge-base "$CandidateSha" "$IntegrationBranch")" || {
            echo "no merge-base between $CandidateSha and $IntegrationBranch" >&2; exit "$UsageExit"; }
    fi
fi

# --- Shipping loader configurations -----------------------------------------
# Together these compile every shipping loader and every shipping option:
#   protected: BOOTX64 with compression, boot encryption, volume unlock and an
#              embedded proof (the RTX set), plus BROOKGUARD with the Dell v5
#              options (scripts/build_dell_loader.py: guarded, alternate
#              recovery, data check);
#   generic:   BROOKGEN, the generic Dell lane (its release pin excludes the
#              legacy compression key, so it needs its own configure);
#   default:   the plain default-configured BOOTX64.
# BROOKINV.efi (inventory) and BROOKPROBE.efi are never shipped and stay off.
# The key, pin and identity values are synthetic gate constants, not real
# keys: they only select which code is compiled, and both sides get the same.
SyntheticKey="5ca1ab1e$(printf '0%.0s' {1..56})"
SyntheticVolumePin="$(printf 'b%.0s' {1..136})"
SyntheticProof="$(printf 'c%.0s' {1..312})"
SyntheticGuardIdentity="$(printf 'd%.0s' {1..96})"
SyntheticDataFirstLba=2048
SyntheticDataSectors=1048576
SyntheticSecurityVersion=1
CommonOptions=(-DBROOK_BUILD_BOOT_INVENTORY=OFF -DBROOK_BUILD_RECOVERY_PROBE=OFF)
ProtectedOptions=(
    -DBROOK_BOOT_COMPRESSION_KEY="$SyntheticKey"
    -DBROOK_BOOT_ENCRYPTION_KEY="$SyntheticKey"
    -DBROOK_BOOT_ENCRYPTION_MIN_VERSION="$SyntheticSecurityVersion"
    -DBROOK_BOOT_ENCRYPTION_VOLUME_V1="$SyntheticVolumePin"
    -DBROOK_BOOT_ENCRYPTION_PROOF="$SyntheticProof"
    -DBROOK_BUILD_GUARDED_BOOTLOADER=ON
    -DBROOK_GUARD_ALTERNATE_RECOVERY=ON
    -DBROOK_GUARD_CHECK_DATA=ON
    -DBROOK_GUARD_IDENTITY="$SyntheticGuardIdentity"
    -DBROOK_GUARD_DATA_FIRST="$SyntheticDataFirstLba"
    -DBROOK_GUARD_DATA_SECTORS="$SyntheticDataSectors"
)
GenericOptions=(-DBROOK_GENERIC_BOOT_PUBLIC_KEY="$SyntheticKey")
Configurations=(protected generic default)
configuration_options() {
    case "$1" in
        protected) echo "${ProtectedOptions[@]}" ;;
        generic) echo "${GenericOptions[@]}" ;;
        default) echo "" ;;
    esac
}
configuration_targets() {
    case "$1" in
        protected) echo "bootloader bootloader_guarded" ;;
        generic) echo "bootloader_generic_dell" ;;
        default) echo "bootloader" ;;
    esac
}

# Every shipping loader the configurations must produce. A missing or extra
# artifact, or a configuration that fails to build, fails the check (exit 5);
# the only exception is listed below.
ExpectedArtifacts=(
    ./default/BOOTX64.efi
    ./generic/BROOKGEN.efi
    ./protected/BOOTX64.efi
    ./protected/BROOKGUARD.efi
)
# Coordinator-accepted exception B1 (port DB blocker B1): at c7b6f08d1 the
# generic Dell loader does not build because src/bootloader/src/main.cpp:540
# and :545 use WipeVolumeKeyPage, undeclared in that build. It is accepted
# only for the 'generic' configuration, only when configure succeeded, and
# only when the build (run with ninja -k 0, so every failing target is
# reported) failed exactly one target, the generic main.cpp object, with
# exactly these compiler diagnostics: every error, fatal error and error
# count line is compared, in order, with paths reduced to file names. Any
# other generic failure fails. Once BROOKGEN
# builds on a side, that side's manifest carries its hash, so a one-sided fix
# differs from the other side and fails; when it builds on both, the
# exception simply stops applying.
AcceptedExceptionConfiguration=generic
AcceptedExceptionId=B1
AcceptedExceptionSignature=$'FAILED: CMakeFiles/bootloader_generic_dell.dir/src/main.cpp.obj\nmain.cpp:540:13: error: use of undeclared identifier \'WipeVolumeKeyPage\'\nmain.cpp:545:9: error: use of undeclared identifier \'WipeVolumeKeyPage\'\n2 errors generated.'
# Bumped whenever the build or comparison rules change, so old cache
# entries are not reused.
AcceptedExceptionBuildStatus=1
GateRevision=3
LoaderBuildFailedExit=5

# Cache entries are keyed by commit and by everything else that shapes the
# output: these configurations and the toolchain versions.
ToolchainIdentity="$(clang --version | head -1; lld-link --version | head -1; cmake --version | head -1)"
ConfigurationKey="$( { declare -f configuration_options configuration_targets
    printf '%s\n' "${CommonOptions[@]}" "${ProtectedOptions[@]}" "${GenericOptions[@]}" "$ToolchainIdentity" \
        "${ExpectedArtifacts[@]}" "$AcceptedExceptionId" "$AcceptedExceptionSignature" "$AcceptedExceptionBuildStatus" "$GateRevision"
    } | sha256sum | cut -c1-16)"

exec 9>"$GateDirectory/lock"
flock 9

prepare_source() {
    local sha="$1"
    if [[ ! -e "$SourceTree/.git" ]]; then
        git_repo worktree add --detach "$SourceTree" "$sha" >/dev/null
    fi
    git -C "$SourceTree" checkout --quiet --detach --force "$sha"
    git -C "$SourceTree" clean --quiet -fdx
    git -C "$SourceTree" submodule update --quiet --init -- vendor/uefi-headers
}


# The build log's failure signature: every failed ninja target and every
# compiler or linker diagnostic of error severity (error, fatal error, the
# "N errors generated." count), in log order, with paths reduced to file
# names. Anything not exactly the accepted signature fails.
error_signature() {
    grep -E '^FAILED: |(^|[: ])(fatal )?error: |^[0-9]+ errors? generated\.' "$1" |
        sed -E -e 's/^FAILED: (\[code=[0-9]+\] )?/FAILED: /' -e 's/ +$//' \
               -e '/^FAILED: /!s#^[^ :]*/##' \
               -e '/^FAILED: /!s#^.*[ ]([^ /]*/)*([^ /]+:[0-9]+:[0-9]+: )#\2#'
}

# Builds every configuration at the checked-out commit into $1 as
# <configuration>/<loader>.efi plus a sorted sha256 manifest. A failed
# configuration is recorded as "ACCEPTED-EXCEPTION <id> <configuration>"
# when it matches the accepted exception, and fails the check otherwise.
build_loaders() {
    local output="$1" configuration target log build_status
    rm -rf "$output"
    mkdir -p "$output"
    : > "$output/exceptions.txt"
    for configuration in "${Configurations[@]}"; do
        rm -rf "$BuildTree"
        log="$output/$configuration.log"
        mkdir -p "$output/$configuration"
        # shellcheck disable=SC2046 # options are single words by construction
        if ! cmake -S "$SourceTree/src/bootloader" -B "$BuildTree" -G Ninja \
                -DCMAKE_TOOLCHAIN_FILE="$SourceTree/cmake/toolchains/uefi-x86_64-clang.cmake" \
                -DCMAKE_BUILD_TYPE=Release -DBROOK_ROOT="$SourceTree" \
                "${CommonOptions[@]}" $(configuration_options "$configuration") > "$log" 2>&1; then
            echo "loader-hash: FAIL: configuration '$configuration' does not configure; see $log" >&2
            exit "$LoaderBuildFailedExit"
        fi
        # shellcheck disable=SC2046
        build_status=0
        cmake --build "$BuildTree" --parallel "$BuildJobs" \
            $(for target in $(configuration_targets "$configuration"); do echo --target "$target"; done) \
            -- -k 0 >> "$log" 2>&1 || build_status=$?
        if (( build_status == 0 )); then
            find "$BuildTree" -maxdepth 1 -name '*.efi' -exec cp {} "$output/$configuration/" \;
        # B1 needs the ordinary compile-failure exit (1) as well as the exact
        # signature: an interrupted or killed build (e.g. 143) can leave a log
        # holding exactly the B1 errors while other targets never ran.
        elif (( build_status == AcceptedExceptionBuildStatus )) &&
             [[ "$configuration" == "$AcceptedExceptionConfiguration" &&
                "$(error_signature "$log" || true)" == "$AcceptedExceptionSignature" ]]; then
            echo "ACCEPTED-EXCEPTION $AcceptedExceptionId $configuration" >> "$output/exceptions.txt"
            echo "loader-hash: ACCEPTED-EXCEPTION $AcceptedExceptionId: '$configuration' fails with the known WipeVolumeKeyPage signature" >&2
        else
            # Nothing is cached: the caller's output directory is only moved
            # into the cache after every configuration has passed.
            echo "loader-hash: FAIL: configuration '$configuration' does not build (exit $build_status); see $log" >&2
            { error_signature "$log" || true; } | head -5 >&2 || true
            exit "$LoaderBuildFailedExit"
        fi
    done
    { (cd "$output" && find . -name '*.efi' | sort | xargs -r sha256sum); cat "$output/exceptions.txt"; } \
        > "$output/manifest.txt"
    rm -rf "$BuildTree"
    validate_manifest "$output/manifest.txt"
}

# The manifest must list exactly the expected artifacts, except a generic
# loader replaced by its accepted-exception line. Run on fresh builds and on
# cache hits, so a stale or truncated cache entry cannot pass.
validate_manifest() {
    local manifest="$1" expected present artifact
    expected="$(for artifact in "${ExpectedArtifacts[@]}"; do
        if [[ "$artifact" == "./$AcceptedExceptionConfiguration/"* ]] &&
           grep -qx "ACCEPTED-EXCEPTION $AcceptedExceptionId $AcceptedExceptionConfiguration" "$manifest"; then
            continue
        fi
        echo "$artifact"
    done)"
    present="$(awk '$2 ~ /\.efi$/ {print $2}' "$manifest")"
    # Zero or one exception marker, never more, and nothing else.
    if (( $(grep -c '^ACCEPTED-EXCEPTION' "$manifest") > 1 )); then
        echo "loader-hash: FAIL: $manifest holds more than one exception marker" >&2
        exit "$LoaderBuildFailedExit"
    fi
    if [[ "$present" != "$expected" ]] ||
       grep -v -E '^[0-9a-f]{64}  \./[a-z]+/[A-Z0-9]+\.efi$' "$manifest" |
           grep -vqx "ACCEPTED-EXCEPTION $AcceptedExceptionId $AcceptedExceptionConfiguration"; then
        echo "loader-hash: FAIL: $manifest does not hold exactly the expected loaders" >&2
        diff <(echo "$expected") <(echo "$present") >&2 || true
        exit "$LoaderBuildFailedExit"
    fi
}

# The comparison the real check ends with, shared with --check-manifests.
compare_manifests() {
    diff -u "$1" "$2"
}

if (( ManifestsOnly )); then
    validate_manifest "$BaseManifest"
    validate_manifest "$CandidateManifest"
    if compare_manifests "$BaseManifest" "$CandidateManifest"; then
        echo "loader-hash: OK: manifests identical"
        exit 0
    fi
    echo "loader-hash: FAIL: a shipping loader differs between the manifests" >&2
    exit "$DifferExit"
fi

base_cache="$CacheDirectory/$BaseSha-$ConfigurationKey"
if [[ ! -f "$base_cache/manifest.txt" || "$ForceControl" == 1 ]]; then
    echo "loader-hash: building merge-base ${BaseSha:0:12} twice (determinism control)"
    prepare_source "$BaseSha"
    build_loaders "$GateDirectory/control-first"
    build_loaders "$GateDirectory/control-second"
    if ! diff -u "$GateDirectory/control-first/manifest.txt" "$GateDirectory/control-second/manifest.txt"; then
        echo "loader-hash: FAIL: two builds of ${BaseSha:0:12} differ; loaders are not reproducible." >&2
        echo "loader-hash: raise a blocker for the coordinator; this check is meaningless until fixed." >&2
        exit "$NotReproducibleExit"
    fi
    rm -rf "$base_cache" "$GateDirectory/control-second"
    mv "$GateDirectory/control-first" "$base_cache"
else
    echo "loader-hash: merge-base ${BaseSha:0:12} cached"
    validate_manifest "$base_cache/manifest.txt"
fi
if grep -q '^ACCEPTED-EXCEPTION' "$base_cache/manifest.txt"; then
    echo "loader-hash: base carries ACCEPTED-EXCEPTION $AcceptedExceptionId (BROOKGEN does not build)"
fi

if [[ "$CandidateSha" == "$BaseSha" ]]; then
    echo "loader-hash: OK: candidate is the merge-base"
    exit 0
fi
echo "loader-hash: building candidate ${CandidateSha:0:12}"
prepare_source "$CandidateSha"
candidate_output="$GateDirectory/candidate"
build_loaders "$candidate_output"
if compare_manifests "$base_cache/manifest.txt" "$candidate_output/manifest.txt"; then
    echo "loader-hash: OK: $(grep -c "\.efi$" "$candidate_output/manifest.txt") shipping loaders identical to ${BaseSha:0:12}"
    exit 0
fi
echo "loader-hash: FAIL: a shipping loader differs from merge-base ${BaseSha:0:12} (PCR4; forbidden before M3)" >&2
exit "$DifferExit"
