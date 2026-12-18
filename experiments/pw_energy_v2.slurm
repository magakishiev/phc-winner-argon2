#!/usr/bin/env bash
#SBATCH --job-name=argon2-pw-energy-v2
#SBATCH --partition=batch
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --ntasks=1
#SBATCH --cpus-per-task=4
#SBATCH --mem=4G
#SBATCH --time=01:00:00
#SBATCH --output=experiments/pw_energy_v2_%j.out
#SBATCH --error=experiments/pw_energy_v2_%j.err
#SBATCH --export=ALL

# ---------------------------------------------------------------------------
# FINAL energy experiment for the experimental persistent-worker Argon2id build.
#
# Design (Paper v2):
#   * One EXCLUSIVE Aion node (--exclusive). The whole node is reserved, so the
#     two-package RAPL readings are the node's total package energy and no other
#     job can inflate them.
#   * The hashing workload is pinned to FOUR fixed logical CPUs
#     (ARGON2_PW_CPUS override available). By default choose_cpus.py selects
#     four logical CPUs on four DISTINCT physical cores within ONE NUMA node
#     (one logical CPU per core) where the topology allows it. The affinity is
#     verified inside the taskset-launched process and recorded.
#   * 16 paired rounds, balanced AB/BA ordering (even rounds baseline-first,
#     odd rounds pw-first), 400 hashes per implementation per round, identical
#     warmup (3) and measurement settings for both builds.
#   * Identical compiler flags except the single experimental macro.
#   * Correctness gate (digest_check baseline vs pw, plus a proof that the
#     persistent path is exercised) runs BEFORE any timed measurement.
#   * Raw two-package RAPL energy is recorded per run; the idle-corrected
#     estimate is recorded SEPARATELY (never merged into the raw total).
#   * Idle package power is measured BEFORE the trials and AGAIN AFTER the
#     trials (thp_bench --idle-only) to document idle-power drift. All
#     observations are retained, including negative idle-corrected differences.
#   * Actual elapsed wall time per run and CPU frequency observations are
#     recorded.
#
# Attribution caveat (kept explicit): exclusive-node two-package RAPL is the
# node's TOTAL package energy during the run. It is NOT total facility energy,
# it is NOT per-process energy, and it does NOT eliminate RAPL model
# uncertainty. The idle-corrected numbers are estimates of the task share only.
#
# Submit from the repository root:
#   cd ~/greenit && sbatch experiments/pw_energy_v2.slurm
# ---------------------------------------------------------------------------

set -euo pipefail

ROOT="${SLURM_SUBMIT_DIR:-$(pwd)}"
cd "$ROOT"
[[ -f src/core.c && -f experiments/thp_bench.c && -f experiments/digest_check.c ]] || {
  echo 'ERROR: submit from the Argon2 repository root.' >&2; exit 1;
}
JOB="${SLURM_JOB_ID:-manual}"
ROUNDS=16
MODE=final
if [[ "${ARGON2_PW_SMOKE:-0}" == 1 ]]; then
  ROUNDS=2
  MODE=smoke
fi
OUT="$ROOT/experiments/pw_energy_v2_results_${JOB}"
mkdir -p "$OUT"
CC="${CC:-cc}"

# --- Reproducible environment record ---------------------------------------
experiments/record_env.sh "$OUT" "$JOB"
if grep -q "^MISSING:" "$OUT/env_record/source_sha256.txt"; then
  echo "ERROR: required source inputs missing" >&2; exit 1
fi
{
  echo "workload=Argon2id_v19_t3_m65536KiB_p4_out32;${ROUNDS}_paired_rounds_400_hashes_each"
  echo "experiment_mode=$MODE"
  echo "node_exclusive=yes"
} >> "$OUT/metadata.txt"

# --- Pin the hashing workload to four fixed logical CPUs -------------------
# Preference: four logical CPUs on four DISTINCT physical cores within ONE
# NUMA node, one logical CPU per core (choose_cpus.py uses lscpu topology).
# Override the selection with ARGON2_PW_CPUS to choose an explicit fixed set.
allowed="$(awk '/^Cpus_allowed_list:/{print $2}' /proc/self/status)"
if [[ -z "${ARGON2_PW_CPUS:-}" ]]; then
  PINNED="$(python3 experiments/choose_cpus.py "$allowed")"
else
  PINNED="$(python3 experiments/choose_cpus.py "$allowed" "$ARGON2_PW_CPUS")"
fi
# Check the actual mask from inside a pinned process, including cpuset effects.
taskset -c "$PINNED" python3 -c 'import os,sys; want=set(map(int,sys.argv[1].split(","))); got=os.sched_getaffinity(0); print("expected", sorted(want), "actual", sorted(got)); sys.exit(0 if want==got else 1)' "$PINNED" > "$OUT/affinity_exact.txt"

IFS=',' read -r -a pinned_arr <<< "$PINNED"
if [ "${#pinned_arr[@]}" -ne 4 ] \
   || [ "$(printf '%s\n' "${pinned_arr[@]}" | sort -u | wc -l | tr -d ' ')" -ne 4 ]; then
  echo "ERROR: need exactly four DISTINCT logical CPUs, got: $PINNED" >&2
  exit 1
fi
if ! taskset -c "$PINNED" true; then
  echo "ERROR: cannot set CPU affinity to $PINNED" >&2
  exit 1
fi

# Verify the affinity inside the taskset-launched PROCESS (not the parent
# shell, whose affinity is not what the timed runs use).
taskset -c "$PINNED" sh -c '
  echo "affinity_inside_process=$(taskset -pc $$)"
  grep Cpus_allowed_list /proc/self/status
  grep Cpus_allowed: /proc/self/status
' > "$OUT/affinity_verified.txt"
{
  echo "pinned_cpus=$PINNED"
  echo "allowed_cpus=$(grep Cpus_allowed_list /proc/self/status)"
  echo "pinned_cpu_topology:"
  for i in "${pinned_arr[@]}"; do
    pkg="$(cat "/sys/devices/system/cpu/cpu${i}/topology/physical_package_id" 2>/dev/null || echo unknown)"
    core="$(cat "/sys/devices/system/cpu/cpu${i}/topology/core_id" 2>/dev/null || echo unknown)"
    node="$(lscpu -p=CPU,NODE | awk -F, -v c="$i" '$1 == c {print $2}')"
    echo "  cpu${i} physical_package_id=$pkg core_id=$core numa_node=$node"
  done
} >> "$OUT/metadata.txt"
cat "$OUT/affinity_verified.txt" >> "$OUT/metadata.txt"

# CPU frequency observations around the trials (recorded, never changed).
snapshot_freq() {
  local tag="$1" i
  {
    echo "# $tag $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "governor=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)"
    for i in "${pinned_arr[@]}"; do
      echo "cpu${i}_scaling_cur_freq_khz=$(cat /sys/devices/system/cpu/cpu${i}/cpufreq/scaling_cur_freq 2>/dev/null || echo unavailable)"
    done
  } > "$OUT/${tag}"
}
snapshot_freq "freq_before.txt"

# --- AVX2 gate (no grep -q in a pipefail pipeline) --------------------------
if ! "$CC" -march=native -dM -E -x c /dev/null > "$OUT/avx2_dump.txt" 2>/dev/null; then
  echo 'ERROR: failed to run the compiler preprocessor for the AVX2 probe.' >&2; exit 1;
fi
if ! grep -q 'define __AVX2__' "$OUT/avx2_dump.txt"; then
  echo 'ERROR: native compiler target lacks AVX2.' >&2; exit 1;
fi

# --- Build both flavours (identical flags, macro is the only difference) ----
make -C experiments clean > "$OUT/clean.log" 2>&1
make -C experiments thp_bench thp_bench_pw digest_check digest_check_pw \
     digest_check_pwdbg > "$OUT/build.log" 2>&1
make -C experiments flags > "$OUT/build_flags.txt"
sha256sum experiments/thp_bench experiments/thp_bench_pw \
         experiments/digest_check experiments/digest_check_pw \
         > "$OUT/binary_sha256.txt"

# --- Correctness gate before any timed measurement --------------------------
timeout 120s experiments/digest_check > "$OUT/digest_baseline.txt"
timeout 120s experiments/digest_check_pw > "$OUT/digest_pw.txt"
diff -u "$OUT/digest_baseline.txt" "$OUT/digest_pw.txt" > "$OUT/digest.diff" || {
  echo 'ERROR: digest check differs between baseline and persistent-workers builds.' >&2; exit 1;
}
timeout 120s experiments/digest_check_pwdbg > "$OUT/digest_pwdbg.out" \
  2> "$OUT/digest_pwdbg.err"
if ! grep -q 'experimental persistent workers active' "$OUT/digest_pwdbg.err"; then
  echo 'ERROR: the persistent-workers path was NOT exercised on this node.' >&2; exit 1;
fi
[[ $(grep -c ' rc=0 ' "$OUT/digest_baseline.txt") -ge 10 ]] || {
  echo 'ERROR: insufficient verified digest cases.' >&2; exit 1;
}
echo "digest gate OK: baseline == persistent-workers across $(grep -c ' rc=0 ' "$OUT/digest_baseline.txt") cases"

# --- Idle package power BEFORE the trials -----------------------------------
if ! taskset -c "$PINNED" experiments/thp_bench --idle-only \
    > "$OUT/idle_before.txt" 2> "$OUT/idle_before.err"; then
  echo 'ERROR: idle power probe before trials failed (RAPL unavailable?).' >&2; exit 1;
fi
if [ "$(grep -c '^idle_domain,' "$OUT/idle_before.txt")" -ne 2 ]; then
  echo 'ERROR: expected exactly two distinct CPU-package RAPL domains.' >&2
  cat "$OUT/idle_before.txt" >&2
  exit 1
fi
# name=value pairs matched by domain name by thp_bench --idle-rate.
IDLE_BEFORE_RATES="$(sed -n 's/^idle_domain,\([^,]*\),\(.*\)/\1=\2/p' "$OUT/idle_before.txt" | paste -sd, -)"
IDLE_DOMAINS="$(sed -n 's/^idle_domain,\([^,]*\),.*/\1/p' "$OUT/idle_before.txt" | paste -sd, -)"
echo "idle_before_rates=$IDLE_BEFORE_RATES" >> "$OUT/metadata.txt"
echo "idle_domains=$IDLE_DOMAINS" >> "$OUT/metadata.txt"

# --- Timed trials ------------------------------------------------------------
EXPECTED=''
ARGS=(--variant malloc --m-cost 65536 --t-cost 3 --lanes 4 --outlen 32 \
      --idle-rate "$IDLE_BEFORE_RATES")
CSV="$OUT/paired_runs.csv"
printf 'round,position,build,hashes,wall_s,ms_per_hash,rapl_domains,raw_uj,idle_uj,corrected_uj,digest\n' > "$CSV"

# Frequency observations DURING the workload (read-only, never changed).
FREQ_PID=""
trap 'if [ -n "$FREQ_PID" ]; then kill "$FREQ_PID" 2>/dev/null || true; wait "$FREQ_PID" 2>/dev/null || true; fi' EXIT
if [ -r /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq ]; then
  (
    while true; do
      ts="$(date -u +%FT%TZ)"
      for i in "${pinned_arr[@]}"; do
        f="$(cat "/sys/devices/system/cpu/cpu${i}/cpufreq/scaling_cur_freq" 2>/dev/null || echo unavailable)"
        echo "$ts,cpu${i},$f"
      done
      sleep 2
    done
  ) > "$OUT/freq_during.txt" 2>/dev/null &
  FREQ_PID=$!
fi

round=0
while [ "$round" -lt "$ROUNDS" ]; do
  if [ $((round % 2)) -eq 0 ]; then
    ORDERS=(baseline pw)
  else
    ORDERS=(pw baseline)
  fi
  for pos in 0 1; do
    build="${ORDERS[$pos]}"
    if [[ "$build" == 'baseline' ]]; then
      bin='experiments/thp_bench'
    else
      bin='experiments/thp_bench_pw'
    fi
    label="r$(printf '%02d' "$round")_p${pos}_${build}"
    echo "RUN $label (round $round pos $pos, order ${ORDERS[0]},${ORDERS[1]}) at $(date -u +%FT%TZ)"
    taskset -c "$PINNED" timeout 180s "$bin" "${ARGS[@]}" \
      --hashes 400 --trials 1 --warmup 3 --quiet \
      --csv "$OUT/${label}.csv" --per-hash "$OUT/${label}_perhash.csv" \
      > "$OUT/${label}.log" 2>&1
    diff -u <(grep "^idle_range," "$OUT/idle_before.txt" | sort) <(grep "^idle_range," "$OUT/${label}.log" | sort)
    digest="$(sed -n 's/^malloc digest:[[:space:]]*//p' "$OUT/${label}.log" | tail -1)"
    [[ -n "$digest" ]] || { echo "ERROR: digest absent for $label" >&2; exit 1; }
    if [[ -z "$EXPECTED" ]]; then EXPECTED="$digest"; fi
    [[ "$digest" == "$EXPECTED" ]] || { echo "ERROR: digest mismatch for $label" >&2; exit 1; }
    # Validate the row with the standard library (reject absent energy/wrong
    # workload), then append it to the paired CSV. Raw energy and the
    # idle-corrected estimate stay in separate columns.
    python3 - "$OUT/${label}.csv" "$OUT/${label}_perhash.csv" "$CSV" \
      "$round" "$pos" "$build" "$EXPECTED" <<'PY'
import csv,sys
source,perhash,target,round_id,pos,build,digest=sys.argv[1:]
with open(source,newline='') as f:
    rows=list(csv.DictReader(f))
if len(rows)!=1: raise SystemExit('ERROR: unexpected benchmark CSV row count')
r=rows[0]
if r['variant']!='malloc' or int(r['hashes'])!=400 or int(r['warmup'])!=3:
    raise SystemExit('ERROR: unintended workload configuration')
if int(r['rapl_energy_uj'])<=0 or r['rapl_domains']=='unsupported':
    raise SystemExit('ERROR: RAPL unavailable. Do not interpret zero as energy.')
domains=r['rapl_domains'].split('+')
if len(domains)!=2 or len(set(domains))!=2:
    raise SystemExit('ERROR: expected precisely two distinct CPU-package RAPL domains, got '+str(domains))
if int(r['energy_estimated'])!=1:
    raise SystemExit('ERROR: unexpected RAPL methodology flag')
with open(perhash,newline='') as f:
    hashes=list(csv.DictReader(f))
if len(hashes)!=400 or any(int(x['rc']) for x in hashes):
    raise SystemExit('ERROR: per-hash status or count invalid')
with open(target,'a',newline='') as f:
    csv.writer(f).writerow([round_id,pos,build,r['hashes'],r['t_wall_s'],
        r['per_hash_ms'],r['rapl_domains'],r['rapl_energy_uj'],
        r['rapl_idle_uj'],r['rapl_corrected_uj'],digest])
PY
  done
  round=$((round + 1))
done

# Stop the during-trial frequency sampler.
if [ -n "$FREQ_PID" ]; then
  kill "$FREQ_PID" 2>/dev/null || true
  wait "$FREQ_PID" 2>/dev/null || true
  FREQ_PID=""
fi

# --- Idle package power AFTER the trials, and frequency observations --------
if ! taskset -c "$PINNED" experiments/thp_bench --idle-only \
    > "$OUT/idle_after.txt" 2> "$OUT/idle_after.err"; then
  echo 'ERROR: idle power probe after trials failed.' >&2; exit 1;
fi
if [ "$(grep -c '^idle_domain,' "$OUT/idle_after.txt")" -ne 2 ]; then
  echo 'ERROR: expected exactly two distinct CPU-package RAPL domains after trials.' >&2
  exit 1
fi
diff -u <(grep "^idle_range," "$OUT/idle_before.txt" | sort) <(grep "^idle_range," "$OUT/idle_after.txt" | sort)
IDLE_AFTER_RATES="$(sed -n 's/^idle_domain,\([^,]*\),\(.*\)/\1=\2/p' "$OUT/idle_after.txt" | paste -sd, -)"
echo "idle_after_rates=$IDLE_AFTER_RATES" >> "$OUT/metadata.txt"
snapshot_freq "freq_after.txt"
{
  echo "idle_before=$(sed -n 's/^idle_total,//p' "$OUT/idle_before.txt") uJ/s"
  echo "idle_after=$(sed -n 's/^idle_total,//p' "$OUT/idle_after.txt") uJ/s"
  echo "job_start=$(sed -n '1p' "$OUT/freq_before.txt" | awk '{print $2}')"
  echo "job_end=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} >> "$OUT/metadata.txt"

echo "== validating $ROUNDS complete pairs and balanced AB/BA ordering ($MODE) =="
python3 - "$OUT/paired_runs.csv" "$ROUNDS" <<'PY'
import csv,sys
rows=list(csv.DictReader(open(sys.argv[1],newline='')))
n=int(sys.argv[2])
if len(rows)!=2*n:
    raise SystemExit(f'ERROR: expected {2*n} timed runs ({n} pairs), found {len(rows)}')
for rd in range(n):
    sub=[r for r in rows if int(r['round'])==rd]
    if len(sub)!=2 or {r['build'] for r in sub}!={'baseline','pw'}:
        raise SystemExit(f'ERROR: round {rd} incomplete or mislabeled')
    bypos={r['position']:r['build'] for r in sub}
    expected='baseline' if rd%2==0 else 'pw'
    if bypos.get('0')!=expected:
        raise SystemExit(f'ERROR: round {rd} not AB/BA balanced (position0={bypos.get("0")})')
print(f'OK: {n} complete pairs, balanced AB/BA ordering')
PY

python3 experiments/pw_energy_analyze.py "$OUT" "$ROUNDS" | tee "$OUT/energy_summary.txt"
echo "RESULTS_DIRECTORY=$OUT"
