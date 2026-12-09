#!/usr/bin/env bash
#SBATCH --job-name=argon2-thp-compare
#SBATCH --partition=batch
#SBATCH --nodes=1
#SBATCH --ntasks=1
#SBATCH --cpus-per-task=4
#SBATCH --mem=2G
#SBATCH --time=01:00:00
#SBATCH --output=experiments/thp_compare_%j.out
#SBATCH --error=experiments/thp_compare_%j.err
#SBATCH --export=ALL

# ---------------------------------------------------------------------------
# Reproducible Transparent-Huge-Pages (THP) comparison, kept as a SEPARATE
# experiment from the persistent-worker work.
#
# Compares the default malloc allocator against a 2 MiB-aligned allocator that
# issues madvise(MADV_HUGEPAGE), using Argon2's allocate_cbk/free_cbk
# callbacks (see experiments/thp_bench.c for the full methodology and its
# attribution caveats).
#
# IMPORTANT: only the BASELINE build (NO -DARGON2_EXPERIMENT_PERSISTENT_WORKERS)
# is used here, so this experiment's baseline is never mixed with the
# persistent-worker control. The two experiments must be analyzed separately.
#
# Submit from the repository root:
#   cd ~/greenit && sbatch experiments/thp_compare.slurm
# ---------------------------------------------------------------------------

set -euo pipefail

ROOT="${SLURM_SUBMIT_DIR:-$(pwd)}"
cd "$ROOT"
[[ -f experiments/thp_bench.c ]] || { echo 'ERROR: submit from the repo root.' >&2; exit 1; }
JOB="${SLURM_JOB_ID:-manual}"
OUT="$ROOT/experiments/thp_compare_results_${JOB}"
mkdir -p "$OUT"
CC="${CC:-cc}"

experiments/record_env.sh "$OUT" "$JOB"
{
  echo "workload=Argon2id_v19_t3_m65536KiB_p4_out32;malloc_vs_thp;6_trials_400_hashes_each"
  echo "build=baseline_only_no_persistent_workers"
} >> "$OUT/metadata.txt"

# AVX2 gate (dump to a file first; grep -q in a pipefail pipeline is avoided).
if ! "$CC" -march=native -dM -E -x c /dev/null > "$OUT/avx2_dump.txt" 2>/dev/null; then
  echo 'ERROR: failed to run the compiler preprocessor for the AVX2 probe.' >&2; exit 1;
fi
if ! grep -q 'define __AVX2__' "$OUT/avx2_dump.txt"; then
  echo 'ERROR: native compiler target lacks AVX2.' >&2; exit 1;
fi

# Baseline only: no persistent-workers macro anywhere in this experiment.
make -C experiments clean > "$OUT/clean.log" 2>&1
make -C experiments thp_bench > "$OUT/build.log" 2>&1
make -C experiments flags > "$OUT/build_flags.txt"
sha256sum experiments/thp_bench > "$OUT/binary_sha256.txt"

echo "== 6 counterbalanced trials: malloc vs thp (2 MiB aligned + MADV_HUGEPAGE) =="
# thp_bench --variant both alternates malloc+thp / thp+malloc across trials.
timeout 600s experiments/thp_bench \
  --variant both --m-cost 65536 --t-cost 3 --lanes 4 --outlen 32 \
  --hashes 400 --trials 6 --warmup 3 \
  --csv "$OUT/thp_compare.csv" --per-hash "$OUT/thp_compare_perhash.csv" \
  > "$OUT/thp_bench.log" 2>&1
[[ $? -eq 0 ]] || { echo 'ERROR: thp_bench run failed.' >&2; exit 1; }

echo "== thp_bench output (includes in-benchmark malloc vs thp digest check) =="
cat "$OUT/thp_bench.log"

python3 experiments/thp_analyze.py "$OUT" | tee "$OUT/thp_summary.txt"
echo "RESULTS_DIRECTORY=$OUT"
