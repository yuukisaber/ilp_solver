#!/usr/bin/env bash
# Run the prefill_upgate ILP problem end-to-end.
# Usage: ./run_prefill_upgate.sh [--no-scale]
#
# Assumes HiGHS shared lib is built at /data/ua09/highs_build/lib/libhighs.so
# (or set HIGHS_LIB_PATH to point at its directory).

set -euo pipefail

ROOT="/data/ua09/cursor/ilp_solver"
PROBLEM="$ROOT/test/prefill_upgate/prefill_upgate_problem.json"
OUTDIR="$ROOT/output/prefill_upgate"

# Locate libhighs.so
if [ -z "${HIGHS_LIB_PATH:-}" ]; then
  if [ -f /data/ua09/highs_build/lib/libhighs.so ]; then
    HIGHS_LIB_PATH=/data/ua09/highs_build/lib
  elif [ -f /data/ua09/highs_build/libhighs.so ]; then
    HIGHS_LIB_PATH=/data/ua09/highs_build
  else
    echo "ERROR: libhighs.so not found. Set HIGHS_LIB_PATH or build HiGHS first." >&2
    exit 1
  fi
fi
export LD_LIBRARY_PATH="$HIGHS_LIB_PATH:${LD_LIBRARY_PATH:-}"

mkdir -p "$OUTDIR"

SCALE=1
if [ "${1:-}" = "--no-scale" ]; then
  SCALE=0
fi

if [ "$SCALE" -eq 1 ]; then
  echo "=== [1/4] scale problem ==="
  python3 "$ROOT/src/util/make_resource_balanced_problem.py" \
    "$PROBLEM" \
    "$OUTDIR/problem_scaled.json" \
    --meta-out "$OUTDIR/scaled_meta.json"

  FASTER=$(python3 -c "import json;print(json.load(open('$OUTDIR/scaled_meta.json'))['faster'])")
  echo "faster=$FASTER"

  echo "=== [2/4] solve scaled problem ==="
  "$ROOT/src/ilp_bank_solver" \
    "$OUTDIR/problem_scaled.json" \
    "$OUTDIR/solution_scaled.json" \
    --threads 4

  echo "=== [3/4] restore real time ==="
  python3 "$ROOT/src/util/adjust_solution_for_plot.py" \
    "$OUTDIR/solution_scaled.json" \
    "$PROBLEM" \
    "$OUTDIR/solution_real.json" \
    --factor "$FASTER"
  SOL="$OUTDIR/solution_real.json"
else
  echo "=== [1/2] solve original problem (no scaling) ==="
  "$ROOT/src/ilp_bank_solver" \
    "$PROBLEM" \
    "$OUTDIR/solution.json" \
    --threads 4
  SOL="$OUTDIR/solution.json"
fi

echo "=== [final] plot ==="
python3 "$ROOT/src/util/final_visual.py" \
  "$SOL" \
  --output-root "$OUTDIR/figs" \
  --num-iterations 4 \
  --suffix prefill_upgate

echo "=== DONE ==="
echo "solution: $SOL"
echo "figures:  $OUTDIR/figs"
