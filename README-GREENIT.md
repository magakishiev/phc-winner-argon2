# Green IT: AI-Assisted Argon2id Optimisation

Experimental research on Argon2id energy efficiency
on the University of Luxembourg Aion HPC cluster (Paper v2, working
branch `greenit-v2`).

## Configuration

- Base implementation: P-H-C/phc-winner-argon2
- Paper v1 commit: `f105b4ddeb194fc9ad982e6643c3bc9558b37e34`
- Hardware target: Aion, AMD EPYC 7H12, Linux, Slurm
- Algorithm: Argon2id v19
- Memory: 65536 KiB
- Iterations: 3
- Parallelism: 4
- Digest: 32 bytes
- Compiler: GCC, `-O3 -march=native`, AVX2
- Secure memory wiping is untouched (`FLAG_clear_internal_memory = 1`).
- Identical input and output across baseline and experimental builds.

## Optimisation

Experimental per-hash persistent worker threads in `src/core.c`. Enable with:

    -DARGON2_EXPERIMENT_PERSISTENT_WORKERS

The baseline implementation is compiled without this macro. The two builds
differ ONLY in this single macro; everything else (compiler flags, workload,
inputs, outputs) is identical. The experimental path is Linux-only and only
applies to the `lanes == threads >= 2` case; every other configuration falls
back to the original scheduler.

### Lifecycle and failure policy (Paper v2)

The experimental block in `src/core.c` now guarantees no deadlock, no use of
freed synchronization state, and no success reported after interrupted
computation:

1. **Startup gate.** Workers wait at a gate barrier until every worker has
   been spawned; the main thread participates once in the gate. No worker
   runs `fill_segment()` before the full pool is alive, so a partial spawn
   can never begin a compute round that cannot complete.
2. **Partial spawn.** If `pthread_create()` fails, both barriers are broken,
   every started worker is joined, and `ARGON2_THREAD_FAIL` is returned.
3. **Bounded barrier wait.** Every barrier uses `pthread_cond_timedwait()`
   against `CLOCK_MONOTONIC` with a default 30 s budget
   (`ARGON2_EXP_BARRIER_TIMEOUT_SEC`, 1..600 s). A worker whose
   `pthread_mutex_lock()` fails cannot wake the others, but the bounded wait
   releases them instead of stranding them. NOTE: the timed wait bounds only
   the condition wait of the remaining participants; it is NOT a bound for a
   mutex left locked by a failed `pthread_mutex_unlock()`/`pthread_cond_broadcast()`
   (or by cancelling a thread inside `pthread_cond_timedwait`).
4. **Synchronization error checks.** Every return code of `pthread_mutex_lock`,
   `pthread_cond_timedwait`, `pthread_cond_broadcast`, `pthread_mutex_unlock`,
   `pthread_cond_destroy` and `pthread_mutex_destroy` is checked. A failed
   broadcast, unlock or destroy is unrecoverable and triggers a documented
   fail-stop: a diagnostic is printed and the process aborts rather than
   returning success or freeing shared state under a live thread.
5. **Join.** `pthread_join()` is retried on `EINTR`. A permanent join failure
   is treated as unrecoverable. The code does NOT cancel the worker (cancelling
   a thread inside `pthread_cond_timedwait` without a cleanup handler can leave
   the mutex locked) and does NOT report success after an interrupted
   computation: it prints a diagnostic and aborts (fail-stop).
6. **Memory.** On every recoverable failure path all workers have been joined,
   so the function securely clears and releases the Argon2 instance memory via
   the context's free callback (custom allocators included). `finalize()` is
   not reached on the failure path, so nothing is freed twice. The original
   (non-experimental) failure behavior is unchanged.

Every recoverable error is reported as `ARGON2_THREAD_FAIL` (or
`ARGON2_MEMORY_ALLOCATION_ERROR` for the impossible allocation failures). No
POSIX error is silently ignored.

## Correctness tests

`make -C experiments test` builds the baseline and experimental binaries and:

- checks that the 13 `digest_check` cases (including the production p=4,
  t=3, m=65536 KiB Argon2id v19 case and p=2, p=8, lanes!=threads) produce
  byte-identical output between the baseline, the persistent-workers build
  and the debug-tagged build;
- proves the persistent path was actually exercised (stderr debug line);
- runs the p=4 (`lanes == threads == 4`) correctness check explicitly in the
  automated workflow, for the baseline and both experimental builds;
- runs the controlled failure-injection tests
  (`experiments/pw_fault_tests.sh`);
- runs the allocation-cleanup test (`fail_cleanup_test`).

`make -C experiments test-sanitize` repeats the fault-injection suite against
an AddressSanitizer/UBSan build (no use-after-free, double-free, or undefined
behaviour), where the toolchain supports it.

`experiments/pw_fault_tests.sh` drives `digest_check_pwinj` (built with
`-DARGON2_EXPERIMENT_TEST_HOOKS`) and injects, via environment variables:

- `ARGON2_PW_FAIL_CREATE_AT=n` – force `pthread_create()` to fail at worker
  `n` (partial spawn; tested at n=0 and n=2);
- `ARGON2_PW_FAIL_SYNC_AT=n` – force the n-th per-slice barrier wait to fail
  exactly as a `pthread_mutex_lock()` failure would (tested at n=0, the first
  round, and n=8, a genuinely later slice);
- `ARGON2_PW_FAIL_WORKER_GATE=1` – force a worker's startup-gate wait to fail;
- `ARGON2_PW_FAIL_MAIN_GATE=1` – force the main thread's startup-gate wait to
  fail (all spawned workers must be joined before cleanup);
- `ARGON2_PW_FAIL_JOIN_AT=n` – force a permanent `pthread_join()` failure,
  tested in a subprocess that must die with SIGABRT (the intentional fail-stop);
- `ARGON2_EXP_BARRIER_TIMEOUT_SEC` – shorten the bounded-wait budget so the
  no-deadlock guarantee is exercised quickly.

Every invocation runs under `timeout`, so any deadlock fails the test instead
of hanging the job. Recoverable failures must exit cleanly; the intentional
fail-stop (SIGABRT) is verified separately in a subprocess. `fail_cleanup_test`
runs 20 failing hashes and asserts the peak RSS stays bounded (i.e. the
released Argon2 memory is not leaked).

Tests actually executed during validation (Linux container, aarch64 Debian,
GCC 12.2): baseline build, experimental builds, `make test` with and without
the macro, all 13 digest cases in three flavours, the 14 fault-injection
tests (plain and ASan/UBSan), and the allocation-cleanup test.
Tests NOT executed: the Slurm jobs themselves and anything requiring Aion
hardware (AVX2 build, RAPL energy, NUMA topology, Slurm accounting), because
no Aion node was available during development. Those run on Aion via the
scripts below.

## Reproduction

From the repository root on Aion:

    # Timing experiment: 6 paired rounds, 400 hashes per build per round.
    sbatch experiments/pw_bench.slurm

    # v1 energy screen (shared node, 6 pairs). Kept for comparison only.
    sbatch experiments/pw_energy.slurm

    # FINAL energy experiment (Paper v2): one exclusive node, four pinned
    # logical CPUs, 16 balanced AB/BA paired rounds, idle power before and
    # after the trials.
    # Optional preflight: same measurement pipeline, just two AB/BA pairs.
    # Smoke results must not be pooled with the final measurement.
    sbatch --time=00:10:00 --export=ALL,ARGON2_PW_SMOKE=1 experiments/pw_energy_v2.slurm
    # After preflight succeeds (do not run concurrent builds in this checkout):
    sbatch --export=ALL,ARGON2_PW_SMOKE=0 experiments/pw_energy_v2.slurm

    # Separate THP comparison (malloc vs 2 MiB + MADV_HUGEPAGE).
    # Baseline only: never mixed with the persistent-worker control.
    sbatch experiments/thp_compare.slurm

Each script is self-contained: it builds everything, runs the correctness
gate before any timing, and writes a results directory plus a full
reproducibility record (see below). The Slurm jobs are NOT submitted
automatically by this repository; submit them manually with `sbatch`.

### Reproducibility record

Every experiment calls `experiments/record_env.sh`, which records into the
results directory:

- `base_commit` (the commit these v2 modifications derive from, recorded in
  `experiments/BASE_COMMIT`) and the ACTUAL `source_commit` of the tree:
  `git` `HEAD` plus dirty-tree status, or `unavailable (no .git)` for an
  archive. An uncommitted or modified tree is NEVER labelled as a clean
  checkout; the real identity of an archive is carried by the source hashes.
- SHA-256 of every relevant source/header/script file (a REQUIRED list, with
  any missing file reported explicitly as `MISSING`, plus a `find` of all
  relevant files), and of the produced binaries.
- Compiler version and the ACTUAL compiler flags used
  (`make -C experiments flags`).
- CPU model and topology (`lscpu`, sockets/cores/threads).
- CPU affinity (`Cpus_allowed_list`, `taskset`) and frequency observations
  (governor, per-CPU `scaling_cur_freq`).
- Kernel, NUMA configuration (`numactl --hardware`) and THP policy
  (`enabled`, `defrag`).
- Slurm allocation (`scontrol show job`) and energy-accounting fields
  (`sacct`), when inside a Slurm job.

## Experimental design (energy v2)

`experiments/pw_energy_v2.slurm` implements the final energy experiment:

- `--exclusive` reservation of one node.
- The hashing workload is pinned to four fixed logical CPUs
  (`ARGON2_PW_CPUS` override available). By default `choose_cpus.py` selects
  four logical CPUs on four DISTINCT physical cores within ONE NUMA node (one
  logical CPU per core) where the topology allows it. The affinity is verified
  INSIDE the `taskset`-launched process (not the parent shell) and the
  physical package/core/NUMA node of each pinned CPU is recorded.
- 16 paired rounds with balanced AB/BA ordering (even rounds baseline-first,
  odd rounds pw-first), 400 hashes per implementation per round, identical
  warmup (3) and measurement settings for both builds. The script verifies
  exactly 16 complete pairs and the balanced ordering before analysing.
- Identical compiler flags except the experimental macro.
- A correctness gate (digest comparison + proof the persistent path runs)
  before any timed measurement.
- RAPL validation: the harness requires two distinct valid CPU-package domains
  with sane counter wrap ranges; `--idle-rate` rates are matched to domains BY
  NAME; idle-corrected values are kept separate from the raw total.
- Raw two-package RAPL energy per run, kept fully separate from the
  idle-corrected estimate (separate CSV columns and separate analyzer rows).
- Idle package power measured BEFORE and AFTER the trials (`thp_bench
  --idle-only`); the analyzer reports both, the drift, and an additional
  idle-corrected estimate based on the mean pre/post rate. Negative
  idle-corrected values are retained, never clamped.
- Actual elapsed wall time per run and CPU frequency observations
  before/after AND during the trials (read-only background sampler; no CPU
  settings are changed).

`experiments/pw_energy_analyze.py` reports, per metric, mean, median, spread,
the paired optimized-minus-baseline differences, the 95% confidence interval
using the correct Student t critical value, and the two-tailed paired t
p-value (`experiments/stats.py`, no numpy/scipy dependency). It distinguishes
a statistically significant saving from a significant energy increase, and
never claims either when the interval includes zero.

## Experimental results

The v1 numbers below are kept for continuity; they are preliminary and were
recorded before the Paper v2 fixes.

Job 16229084:
- Runtime reduction: 3.52%

Job 16229164:
- Runtime reduction: 3.29%
- Idle-corrected two-package RAPL estimate: -3.44%

No new numbers are claimed here. The Paper v2 experiments must be run on Aion
with the scripts above before any new claim is made.

## Limitations

- The experimental persistent-worker path is a research prototype, not
  production-ready cryptographic code. It is Linux-only, guarded by a macro,
  and excluded from GENKAT builds.
- Exclusive-node two-package RAPL measures the total package energy of both
  physical CPUs of the reserved node while the run executes. It is NOT total
  facility energy, it is NOT per-process energy, and it does NOT eliminate
  RAPL model uncertainty (counter range, kernel and I/O activity, idle
  leakage of every other core, the harness's own non-hashing work, frequency
  and temperature drift).
- Idle-corrected values are estimates of the task share only, and are only as
  good as the idle-power model and its drift between the before/after probes.
- A positive (or negative) energy result is credible only if reproducible
  across independent jobs and attributable after the caveats above.
- The pairs come from a single job; CPU frequency and idle-power drift may
  violate the independent-pair assumption.
- `ARGON2_EXP_BARRIER_TIMEOUT_SEC` bounds barrier waits as a safety net; it is
  configurable but must be larger than the per-slice wall time of the
  workload.

## Files required for review

- `src/core.c` — persistent-worker implementation and failure policy
- `src/argon2.c` — error-return audit comment after `fill_memory_blocks()`
- `experiments/Makefile` — builds all flavours, `test`, `test-sanitize`, `flags`
- `experiments/digest_check.c` — deterministic digest cases (p=4 and more)
- `experiments/pw_fault_tests.sh` — failure-injection tests (recoverable + fail-stop)
- `experiments/fail_cleanup_test.c` — allocation-cleanup (peak-RSS) test
- `experiments/record_env.sh`, `experiments/BASE_COMMIT` — reproducibility and provenance
- `experiments/choose_cpus.py` — pinned-CPU selection (distinct cores, one NUMA node)
- `experiments/pw_bench.slurm` — timing experiment
- `experiments/pw_energy.slurm` — v1 energy screen
- `experiments/pw_energy_v2.slurm` — final energy experiment
- `experiments/thp_compare.slurm` — separate THP comparison
- `experiments/thp_bench.c` — benchmark/RAPL harness
- `experiments/pw_analyze.py`, `experiments/pw_energy_analyze.py`,
  `experiments/thp_analyze.py`, `experiments/stats.py` — analyzers
