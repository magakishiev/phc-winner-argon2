#!/bin/bash
# ---------------------------------------------------------------------------
# Fault-injection tests for the experimental persistent-worker path in
# src/core.c (built with -DARGON2_EXPERIMENT_TEST_HOOKS).
#
# Purpose: prove that the reviewer-identified failure modes cannot deadlock or
# free live worker data:
#   1. sync-barrier mutex-lock failure (ARGON2_PW_FAIL_SYNC_AT) must not
#      strand the other workers; the bounded barrier wait releases them
#      (tested on the very first round and on a genuinely later slice).
#   2. partial pthread_create() failure (ARGON2_PW_FAIL_CREATE_AT) must not
#      deadlock; the startup gate is broken and the started workers are joined.
#   3. a worker's startup-gate failure (ARGON2_PW_FAIL_WORKER_GATE) and the
#      main thread's startup-gate failure (ARGON2_PW_FAIL_MAIN_GATE) must not
#      deadlock; every spawned worker is joined before cleanup.
#   4. a permanent pthread_join failure (ARGON2_PW_FAIL_JOIN_AT) triggers the
#      INTENTIONAL fail-stop (SIGABRT) in a subprocess, never a hang and never
#      a misleading ARGON2_OK result.
#
# Recoverable errors (1-3) are tested in-process and must exit cleanly within
# the timeout. The intentional fail-stop (4) is tested in a subprocess that
# must die with SIGABRT. Allocation cleanup after recoverable failure is
# checked separately by experiments/fail_cleanup_test (peak RSS must stay
# bounded). Every invocation is wrapped in `timeout`, so any deadlock fails the
# test instead of hanging the job.
#
# Usage: bash experiments/pw_fault_tests.sh [results-dir]
#   Default results dir: experiments/pw_fault_test_results
#   PW_FAULT_BIN   overrides the fault-injection binary (e.g. the ASan/UBSan
#                  build digest_check_pwsan).
#   PW_FAULT_TIMEOUT  per-case timeout in seconds (default 120).
# ---------------------------------------------------------------------------

set -u
ulimit -c 0
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1}"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
OUT="${1:-$ROOT/experiments/pw_fault_test_results}"
mkdir -p "$OUT"
BIN="${PW_FAULT_BIN:-experiments/digest_check_pwinj}"
BASE_BIN="${PW_FAULT_BASE_BIN:-experiments/digest_check}"
CLEANUP_BIN="${PW_FAULT_CLEANUP_BIN:-experiments/fail_cleanup_test}"
TIMEOUT=${PW_FAULT_TIMEOUT:-120}

[[ -x "$BIN" ]] || { echo "FAIL: $BIN not built (make -C experiments digest_check_pwinj)" >&2; exit 1; }
[[ -x "$BASE_BIN" ]] || { echo "FAIL: $BASE_BIN not built" >&2; exit 1; }
[[ -x "$CLEANUP_BIN" ]] || { echo "FAIL: $CLEANUP_BIN not built" >&2; exit 1; }

pass=0
fail=0

ok()   { pass=$((pass + 1)); }
bad()  { fail=$((fail + 1)); }

# run_recoverable <name> <timeout> <env...> -- run a case that must finish
# within the timeout and exit with a NONZERO status (some hashes failed with
# ARGON2_THREAD_FAIL) but must NOT hang (124) and must NOT hit the fail-stop
# path (SIGABRT).
run_recoverable() {
  local name="$1"; shift
  local to="$1"; shift
  timeout "$to" env "$@" "$BIN" > "$OUT/$name.out" 2> "$OUT/$name.err"
  local rc=$?
  if [ "$rc" -eq 124 ]; then
    echo "FAIL  $name: DEADLOCK detected (timed out after ${to}s)"
    bad; return 1
  fi
  if [ "$rc" -eq 134 ] || grep -q 'unrecoverable.*aborting' "$OUT/$name.err"; then
    echo "FAIL  $name: unexpected fail-stop (SIGABRT) on a recoverable path"
    bad; return 1
  fi
  if [ "$rc" -ne 1 ] || grep -Eq "AddressSanitizer|LeakSanitizer|runtime error:" "$OUT/$name.err"; then
    echo "FAIL  $name: expected ordinary exit 1 without sanitizer findings; got $rc"
    bad; return 1
  fi
  echo "PASS  $name (exit $rc, ${to}s budget)"
  ok; return 0
}

# run_failstop <name> <timeout> <env...> -- run a case that must die with
# SIGABRT (the intentional fail-stop for a permanent join failure).
run_failstop() {
  local name="$1"; shift
  local to="$1"; shift
  timeout "$to" env "$@" "$BIN" > "$OUT/$name.out" 2> "$OUT/$name.err"
  local rc=$?
  if [ "$rc" -ne 134 ]; then
    echo "FAIL  $name: expected SIGABRT (134), got rc=$rc"
    bad; return 1
  fi
  if ! grep -q 'unrecoverable pthread_join' "$OUT/$name.err"; then
    echo "FAIL  $name: fail-stop diagnostic not printed"
    bad; return 1
  fi
  echo "PASS  $name (SIGABRT as intended)"
  ok; return 0
}

# run_control <name> <timeout> <env...> -- run a case that must finish within
# the timeout and exit ZERO (no injection: every hash succeeds).
run_control() {
  local name="$1"; shift
  local to="$1"; shift
  timeout "$to" env "$@" "$BIN" > "$OUT/$name.out" 2> "$OUT/$name.err"
  local rc=$?
  if [ "$rc" -eq 124 ]; then
    echo "FAIL  $name: DEADLOCK detected (timed out after ${to}s)"
    bad; return 1
  fi
  if [ "$rc" -ne 0 ]; then
    echo "FAIL  $name: expected exit 0, got $rc"
    bad; return 1
  fi
  echo "PASS  $name (exit 0, ${to}s budget)"
  ok; return 0
}

echo "== build reference digest for the control comparison =="
"$BASE_BIN" > "$OUT/base.out" 2> "$OUT/base.err"
echo "reference exit=$?"

echo "== control: no injection, persistent path must succeed and match baseline =="
run_control control 60 ARGON2_PW_FAIL_CREATE_AT=-1 ARGON2_PW_FAIL_SYNC_AT=-1
if diff -q "$OUT/control.out" "$OUT/base.out" > /dev/null; then
  echo "PASS  control digest == baseline"; ok
else
  echo "FAIL  control: digest output differs from baseline"; bad
fi
if grep -q 'rc=0 ' "$OUT/control.out"; then ok; else echo "FAIL  control: no successful cases"; bad; fi
if [ "$(grep -c 'experimental persistent workers active' "$OUT/control.err")" -ge 1 ]; then
  echo "PASS  control exercised the persistent path"; ok
else
  echo "FAIL  control: persistent path was NOT exercised"; bad
fi

echo "== partial thread creation at worker 0 (no worker ever spawns) =="
run_recoverable create_at0 "$TIMEOUT" ARGON2_PW_FAIL_CREATE_AT=0
grep -q 'injected pthread_create failure at worker 0' "$OUT/create_at0.err" \
  && { echo "PASS  create_at0: injection observed"; ok; } \
  || { echo "FAIL  create_at0: injection not observed"; bad; }

echo "== partial thread creation at worker 2 (workers 0,1 already at the gate) =="
run_recoverable create_at2 "$TIMEOUT" ARGON2_PW_FAIL_CREATE_AT=2
grep -q 'injected pthread_create failure at worker 2' "$OUT/create_at2.err" \
  && { echo "PASS  create_at2: injection observed"; ok; } \
  || { echo "FAIL  create_at2: injection not observed"; bad; }

echo "== sync-barrier mutex-lock failure on the very first sync round =="
run_recoverable sync_at0 "$TIMEOUT" ARGON2_PW_FAIL_SYNC_AT=0 ARGON2_EXP_BARRIER_TIMEOUT_SEC=1

echo "== sync-barrier mutex-lock failure on a genuinely later slice =="
run_recoverable sync_at8 "$TIMEOUT" ARGON2_PW_FAIL_SYNC_AT=8 ARGON2_EXP_BARRIER_TIMEOUT_SEC=1

echo "== worker startup-gate failure (remaining workers released by the bounded wait) =="
run_recoverable worker_gate "$TIMEOUT" ARGON2_PW_FAIL_WORKER_GATE=0 ARGON2_EXP_BARRIER_TIMEOUT_SEC=1

echo "== main-thread startup-gate failure (all spawned workers joined before cleanup) =="
run_recoverable main_gate "$TIMEOUT" ARGON2_PW_FAIL_MAIN_GATE=1

echo "== permanent pthread_join failure: intentional fail-stop (SIGABRT) in a subprocess =="
run_failstop join_fail "$TIMEOUT" ARGON2_PW_FAIL_JOIN_AT=0

echo "== allocation cleanup after recoverable failure (peak RSS must stay bounded) =="
if timeout 120s env ARGON2_PW_FAIL_CREATE_AT=1 "$CLEANUP_BIN" \
    > "$OUT/fail_cleanup.out" 2> "$OUT/fail_cleanup.err"; then
  cat "$OUT/fail_cleanup.out"
  echo "PASS  allocation cleanup: memory released after recoverable failures"; ok
else
  echo "FAIL  allocation cleanup:"
  cat "$OUT/fail_cleanup.out" "$OUT/fail_cleanup.err" 2>/dev/null
  bad
fi

echo
echo "=================================================="
echo "fault tests: $pass passed, $fail failed"
echo "results directory: $OUT"
echo "=================================================="
[ "$fail" -eq 0 ]
