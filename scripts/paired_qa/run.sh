#!/usr/bin/env bash
# Rerun the paired RTX receiver QEMU acceptance.
#   run.sh RUN_DIR EVIDENCE_DIR TAG ARM [ARM...] [-- extra adapter args]
# RUN_DIR holds ab/A, ab/B (prepare_sets.py) and private/update.seed.
set -euo pipefail
run=$1 evidence=$2 tag=$3; shift 3
arms=(); extra=()
while (($#)); do
  if [[ $1 == -- ]]; then shift; extra=("$@"); break; fi
  arms+=(--arm "$1"); shift
done
here=$(cd "$(dirname "$0")" && pwd)
unset WAYLAND_DISPLAY DISPLAY BROOK_MC_DIRECT_OVERRIDE
export OPENSSL=${OPENSSL:-/nix/store/141qq30xdm1bgjpy7fw6qin2ymm641f0-openssl-3.6.3-bin/bin/openssl}
python=${PYTHON:-/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3}
exec "$python" "$here/paired_rtx_qemu_qa.py" "${arms[@]}" \
  --set-a "$run/ab/A" --set-b "$run/ab/B" --update-seed "$run/private/update.seed" \
  --mc-root "${MC_ROOT:-/data/Programming/Codex/Brook/build/mc-paired-channels-10dec}" \
  --private "$run/private/$tag" --out "$evidence/$tag" "${extra[@]}"
