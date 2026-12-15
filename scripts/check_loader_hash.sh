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
#
# Both sides are built in one fixed scratch worktree path and one fixed build
# path, so path-dependent output (__FILE__, debug paths) is identical by
# construction. Whenever a base is built cold, it is built twice and the two
# results must match before it is cached: the check is meaningless unless
# the loaders are reproducible.
#
# Exit codes: 0 identical; 3 a loader differs; 4 the determinism control
# failed (raise a blocker for the coordinator); 2 usage or build error.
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
while (($#)); do
    case "$1" in
        --base) BaseReference="${2:?--base needs a ref}"; shift 2 ;;
        --control) ForceControl=1; shift ;;
        -h|--help) usage ;;
        -*) echo "unknown option $1" >&2; usage ;;
        *) [[ -z "$Candidate" ]] || usage; Candidate="$1"; shift ;;
    esac
done
[[ -n "$Candidate" ]] || usage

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

CandidateSha="$(git_repo rev-parse --verify "$Candidate^{commit}")" || {
    echo "cannot resolve candidate $Candidate" >&2; exit "$UsageExit"; }
if [[ -n "$BaseReference" ]]; then
    BaseSha="$(git_repo rev-parse --verify "$BaseReference^{commit}")"
else
    BaseSha="$(git_repo merge-base "$CandidateSha" "$IntegrationBranch")" || {
        echo "no merge-base between $CandidateSha and $IntegrationBranch" >&2; exit "$UsageExit"; }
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

# Cache entries are keyed by commit and by everything else that shapes the
# output: these configurations and the toolchain versions.
ToolchainIdentity="$(clang --version | head -1; lld-link --version | head -1; cmake --version | head -1)"
ConfigurationKey="$( { declare -f configuration_options configuration_targets
    printf '%s\n' "${CommonOptions[@]}" "${ProtectedOptions[@]}" "${GenericOptions[@]}" "$ToolchainIdentity"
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

# Builds every configuration at the checked-out commit into $1 as
# <configuration>/<loader>.efi plus a sorted sha256 manifest. A configuration
# that does not build is recorded in the manifest as BUILD-FAILED, so a
# candidate passes only if it fails in exactly the same way: a Rust-port
# branch may not touch the loader, so it can neither fix nor be blamed for a
# loader that was already broken at the base.
build_loaders() {
    local output="$1" configuration target log
    rm -rf "$output"
    mkdir -p "$output"
    : > "$output/failures.txt"
    for configuration in "${Configurations[@]}"; do
        rm -rf "$BuildTree"
        log="$output/$configuration.log"
        mkdir -p "$output/$configuration"
        # shellcheck disable=SC2046 # options are single words by construction
        if cmake -S "$SourceTree/src/bootloader" -B "$BuildTree" -G Ninja \
                -DCMAKE_TOOLCHAIN_FILE="$SourceTree/cmake/toolchains/uefi-x86_64-clang.cmake" \
                -DCMAKE_BUILD_TYPE=Release -DBROOK_ROOT="$SourceTree" \
                "${CommonOptions[@]}" $(configuration_options "$configuration") > "$log" 2>&1 &&
            cmake --build "$BuildTree" --parallel "$BuildJobs" \
                $(for target in $(configuration_targets "$configuration"); do echo --target "$target"; done) \
                >> "$log" 2>&1; then
            find "$BuildTree" -maxdepth 1 -name '*.efi' -exec cp {} "$output/$configuration/" \;
        else
            echo "BUILD-FAILED $configuration" >> "$output/failures.txt"
            echo "loader-hash: warning: configuration '$configuration' does not build; see $log" >&2
            grep -m3 -o 'error: .*' "$log" >&2 || true
        fi
    done
    { (cd "$output" && find . -name '*.efi' | sort | xargs -r sha256sum); cat "$output/failures.txt"; } \
        > "$output/manifest.txt"
    rm -rf "$BuildTree"
}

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
fi

if [[ "$CandidateSha" == "$BaseSha" ]]; then
    echo "loader-hash: OK: candidate is the merge-base"
    exit 0
fi
echo "loader-hash: building candidate ${CandidateSha:0:12}"
prepare_source "$CandidateSha"
candidate_output="$GateDirectory/candidate"
build_loaders "$candidate_output"
if diff -u "$base_cache/manifest.txt" "$candidate_output/manifest.txt"; then
    echo "loader-hash: OK: $(grep -c "\.efi$" "$candidate_output/manifest.txt") shipping loaders identical to ${BaseSha:0:12}"
    exit 0
fi
echo "loader-hash: FAIL: a shipping loader differs from merge-base ${BaseSha:0:12} (PCR4; forbidden before M3)" >&2
exit "$DifferExit"
