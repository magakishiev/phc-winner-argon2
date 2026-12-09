#!/bin/bash
# ---------------------------------------------------------------------------
# Reproducibility environment recorder for the Argon2 HPC experiments.
#
# Usage: record_env.sh <output-dir> <job-id>
#
# Appends a metadata block to <output-dir>/metadata.txt and writes raw
# machine-readable details to <output-dir>/env_record/:
#
#   git_commit.txt         base_commit (from experiments/BASE_COMMIT) and the
#                          ACTUAL source_commit + dirty-tree status; an archive
#                          without a .git directory is recorded as such, never
#                          as a clean checkout
#   source_sha256.txt      SHA-256 of every source/header/script file (a
#                          REQUIRED list, with MISSING reported explicitly,
#                          plus a find of all relevant files)
#   compiler.txt           compiler version(s)
#   build_flags.txt        effective CC/CFLAGS/CPPFLAGS/LDFLAGS from the
#                          experiments Makefile (make -C experiments flags)
#   cpu_topology.txt       lscpu output
#   cpuinfo_model.txt      /proc/cpuinfo model / sockets / cores / threads
#   affinity.txt           Cpus_allowed_list and taskset mask for this process
#   frequencies.txt        cpufreq governor and current frequency per CPU
#   numa.txt               numactl --hardware (when available)
#   kernel.txt             uname -srmo
#   thp.txt                transparent_hugepage enabled + defrag policy
#   slurm_allocation.txt   scontrol show job (Slurm only)
#   slurm_accounting.txt   sacct energy/accounting fields (Slurm only)
#
# Every command is guarded so a missing tool or file (e.g. numactl, cpufreq
# sysfs on a VM) records "unavailable" instead of aborting the experiment.
# ---------------------------------------------------------------------------

set -u

OUT="${1:?usage: record_env.sh <output-dir> <job-id>}"
JOB="${2:?usage: record_env.sh <output-dir> <job-id>}"
CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REC="$OUT/env_record"
mkdir -p "$REC"

# run_quiet <file> <cmd...> : run a command, ignore failures, save stdout.
run_quiet() {
  local f="$1"; shift
  "$@" > "$f" 2>&1 || true
}

# Provenance: distinguish the BASE commit (the commit these v2 modifications
# derive from, recorded in experiments/BASE_COMMIT) from the ACTUAL source
# commit of this tree. An uncommitted modified tree is NEVER labelled clean.
base_commit="$(tr -d '[:space:]' < "$ROOT/experiments/BASE_COMMIT" 2>/dev/null || echo unknown)"
if [ "$base_commit" = "unknown" ]; then
  echo "MISSING: experiments/BASE_COMMIT (base commit not recorded)" > "$REC/git_commit.txt"
fi

if command -v git > /dev/null 2>&1 && git rev-parse --is-inside-work-tree > /dev/null 2>&1; then
  head="$(git rev-parse HEAD 2>/dev/null || echo unknown)"
  git status --porcelain --untracked-files=no > "$REC/dirty_files.txt"
  git ls-files --others --exclude-standard -- src include experiments Makefile README-GREENIT.md |
    grep -E '(\.(c|h|py|sh|slurm)$|(^|/)Makefile$|(^|/)BASE_COMMIT$|^README-GREENIT\.md$)' |
    sed 's/^/?? /' >> "$REC/dirty_files.txt"
  dirty="$(wc -l < "$REC/dirty_files.txt" | tr -d ' ')"
  if [ "${dirty:-1}" -eq 0 ]; then
    source_commit="$head"
    source_tree="clean"
  else
    source_commit="${head}+uncommitted"
    source_tree="DIRTY ($dirty files)"
  fi
  {
    echo "base_commit=$base_commit"
    echo "source_commit=$source_commit"
    echo "source_tree=$source_tree"
    echo "git_head=$head"
    echo "uncommitted_files=$dirty"
    echo "dirty_list_see=dirty_files.txt"
  } > "$REC/git_commit.txt"
else
  source_commit="unavailable (no .git)"
  source_tree="archive; uncommitted state cannot be verified (base_commit=$base_commit); identity is carried by the source hashes below"
  {
    echo "base_commit=$base_commit"
    echo "source_commit=$source_commit"
    echo "source_tree=$source_tree"
    echo "note=no .git directory; do NOT treat this archive as a clean checkout of $base_commit"
  } > "$REC/git_commit.txt"
fi

# SHA-256 of every relevant source/header/script file. A REQUIRED list is
# checked explicitly so a missing input is reported as MISSING, never silently
# skipped, and a full find covers any additional relevant file.
REQUIRED_FILES="
Makefile
src/argon2.c src/core.c src/ref.c src/opt.c src/thread.c src/encoding.c
src/genkat.c src/run.c src/bench.c src/test.c src/core.h src/thread.h
src/blake2/blake2b.c src/blake2/blake2.h src/blake2/blake2-impl.h
include/argon2.h
experiments/Makefile experiments/thp_bench.c experiments/digest_check.c
experiments/fail_cleanup_test.c experiments/pw_bench.slurm
experiments/pw_energy.slurm experiments/pw_energy_v2.slurm
experiments/thp_compare.slurm experiments/record_env.sh
experiments/pw_fault_tests.sh experiments/choose_cpus.py
experiments/pw_analyze.py experiments/pw_energy_analyze.py
experiments/thp_analyze.py experiments/stats.py experiments/BASE_COMMIT
"
{
  echo "# required source/header/script checksums"
  for f in $REQUIRED_FILES; do
    if [ -r "$ROOT/$f" ]; then
      sha256sum "$ROOT/$f" | sed "s|$ROOT/||"
    else
      echo "MISSING: $f"
    fi
  done
  echo
  echo "# additional relevant files present in the tree"
  cd "$ROOT"
  find src include experiments \
       -type f \( -name '*.c' -o -name '*.h' -o -name '*.py' -o -name '*.slurm' \
                  -o -name '*.sh' -o -name 'Makefile' \) \
       2>/dev/null | sort | while read -r f; do
    sha256sum "$f" 2>/dev/null || echo "MISSING: $f"
  done
} > "$REC/source_sha256.txt"

# Compiler version and ACTUAL flags from the experiments Makefile.
{
  echo "CC=$CC"
  "$CC" --version 2>/dev/null | head -3 || echo "compiler version unavailable"
} > "$REC/compiler.txt"

# CPU model and topology.
{
  echo "cpu_model=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null || echo unknown)"
  echo "cpu_sockets=$(grep 'physical id' /proc/cpuinfo 2>/dev/null | sort -u | wc -l | tr -d ' ')"
  echo "cpu_cores=$(grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo unknown)"
  echo "cpu_threads_per_core=$(grep 'cpu cores' /proc/cpuinfo 2>/dev/null | head -1)"
} > "$REC/cpuinfo_model.txt"
run_quiet "$REC/cpu_topology.txt" lscpu

# CPU affinity of this process.
{
  echo "allowed_cpus=$(grep Cpus_allowed_list /proc/self/status 2>/dev/null || echo unknown)"
  echo "allowed_mask=$(grep Cpus_allowed: /proc/self/status 2>/dev/null || echo unknown)"
  echo "taskset_pc=$(taskset -pc $$ 2>/dev/null || echo unavailable)"
} > "$REC/affinity.txt"

# Frequency observations (per-CPU governor and current frequency, if readable).
{
  echo "governor=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)"
  echo "max_freq_khz=$(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq 2>/dev/null || echo unknown)"
  n="$(grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo 0)"
  i=0
  while [ "$i" -lt "$n" ]; do
    f=$(cat "/sys/devices/system/cpu/cpu${i}/cpufreq/scaling_cur_freq" 2>/dev/null || echo unavailable)
    echo "cpu${i}_cur_freq_khz=$f"
    i=$((i + 1))
  done
} > "$REC/frequencies.txt"

# NUMA topology.
run_quiet "$REC/numa.txt" numactl --hardware

# THP policy.
{
  echo "enabled=$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unavailable)"
  echo "defrag=$(cat /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || echo unavailable)"
  echo "khugepaged=$(cat /sys/kernel/mm/transparent_hugepage/khugepaged/defrag 2>/dev/null || echo unavailable)"
} > "$REC/thp.txt"

# Slurm allocation and energy-accounting fields (only inside a Slurm job).
if [ -n "${SLURM_JOB_ID:-}" ] && command -v scontrol > /dev/null 2>&1; then
  scontrol show job "$SLURM_JOB_ID" > "$REC/slurm_allocation.txt" 2>/dev/null || \
    echo "scontrol unavailable" > "$REC/slurm_allocation.txt"
fi
if [ -n "${SLURM_JOB_ID:-}" ] && command -v sacct > /dev/null 2>&1; then
  # Energy fields may be unpopulated on Aion; record whatever the accounter
  # reports, including empty values.
  sacct -j "$SLURM_JOB_ID" --format=JobID,JobName,State,ExitCode,Elapsed,NodeList,ConsumedEnergy,AllocCPUS,ReqMem,MaxRSS,Account,Partition \
    > "$REC/slurm_accounting.txt" 2>/dev/null || \
    echo "sacct unavailable" > "$REC/slurm_accounting.txt"
fi

# Compiler version and ACTUAL flags from the experiments Makefile.
make -C "$ROOT/experiments" flags > "$REC/build_flags.txt" 2>/dev/null || \
  echo "make -C experiments flags unavailable" > "$REC/build_flags.txt"

# Append the block to metadata.txt.
{
  echo
  echo "## environment record ($(date -u +%Y-%m-%dT%H:%M:%SZ)) ##"
  echo "base_commit=$base_commit"
  echo "source_commit=$source_commit"
  echo "source_tree=$source_tree"
  echo "kernel=$(uname -srmo 2>/dev/null || echo unknown)"
  echo "node=$(hostname)"
  echo "job=$JOB"
  echo "compiler=$($CC --version 2>/dev/null | head -1 || echo unknown)"
  echo "cpu_model=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null || echo unknown)"
  echo "cpu_sockets=$(grep 'physical id' /proc/cpuinfo 2>/dev/null | sort -u | wc -l | tr -d ' ')"
  echo "cpu_cores=$(grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo unknown)"
  echo "allowed_cpus=$(grep Cpus_allowed_list /proc/self/status 2>/dev/null || echo unknown)"
  echo "thp_enabled=$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null | tr '\n' ' ')"
  echo "see env_record/ for full details"
} >> "$OUT/metadata.txt" 2>/dev/null

echo "record_env: metadata written to $OUT/metadata.txt and $REC"
