#!/usr/bin/env bash
# Run CIR points-to analysis and emit remarks, one file at a time.
#
# Usage:
#   scripts/run_points_to.sh out/ptaben/cir
#   scripts/run_points_to.sh out/polybench/cir/atax.mlir
#
# Output (stdout), one remark per line:
#   <file>\t<path>:<line>:<col>: remark: [Analysis|Missed] PointsTo ...
#
# Sequential execution is intentional: parallel cir-opt processes writing to a
# shared pipe can interleave and corrupt the remark lines.
set -euo pipefail

CIR_OPT="${CIR_OPT:-/home/medicalwealth/llvm-project/build/bin/cir-opt}"

if [[ $# -lt 1 ]]; then
  echo "usage: $0 <file.mlir|directory> [...]" >&2
  exit 2
fi

files=()
for arg in "$@"; do
  if [[ -d "$arg" ]]; then
    while IFS= read -r -d '' f; do
      files+=("$f")
    done < <(find "$arg" -name '*.mlir' -print0 | sort -z)
  else
    files+=("$arg")
  fi
done

for f in "${files[@]}"; do
  "$CIR_OPT" "$f" \
    --remarks-filter=points-to -o /dev/null \
    -pass-pipeline='builtin.module(cir.func(test-cir-points-to))' 2>&1 \
    | grep 'remark:' \
    | sed "s|^|$f\t|" || true
done
