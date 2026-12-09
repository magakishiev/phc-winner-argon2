#!/usr/bin/env python3
"""Analyze the separate Transparent-Huge-Pages (THP) comparison.

Reads the thp_bench CSV (--variant both) produced by
experiments/thp_compare.slurm. Reports, per variant, mean/median/spread and,
per trial, the paired thp-minus-malloc differences with the mean, median,
95% Student t confidence interval and two-tailed paired t p-value.

This experiment compares the malloc allocator against a 2 MiB-aligned
allocator using madvise(MADV_HUGEPAGE). It is intentionally SEPARATE from the
persistent-worker experiment: thp_compare.slurm builds ONLY the baseline (no
- DARGON2_EXPERIMENT_PERSISTENT_WORKERS), so its baseline is never mixed with
the persistent-worker control. See the docstring in thp_bench.c for the
measurement and attribution caveats.
"""

import csv
import sys
from pathlib import Path

import stats as S


def main():
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(".")
    csv_path = root / "thp_compare.csv"
    if not csv_path.exists():
        print(f"error: {csv_path} not found", file=sys.stderr)
        return 1
    with csv_path.open(newline="") as f:
        rows = list(csv.DictReader(f))

    by_variant = {}
    by_trial = {}
    for r in rows:
        if r["variant"] not in ("malloc", "thp"):
            raise ValueError(f"unexpected variant {r['variant']}")
        trial = int(r["trial"])
        ms = float(r["per_hash_ms"])
        by_variant.setdefault(r["variant"], []).append(ms)
        by_trial.setdefault(trial, {})[r["variant"]] = ms
        if r["variant"] == "thp" and "thp" in r["rapl_domains"]:
            _ = r  # energy columns exist but are secondary for this screen

    print(f"File: {csv_path}  ({len(rows)} timed runs)")
    print(f"{'variant':<8}{'n':>3}{'mean ms':>10}{'median ms':>11}"
          f"{'sd ms':>9}{'min ms':>9}{'max ms':>9}")
    for v in ("malloc", "thp"):
        mean, med, sd, spread, lo, hi = S.describe(by_variant[v])
        print(f"{v:<8}{len(by_variant[v]):>3}{mean:>10.4f}{med:>11.4f}"
              f"{sd:>9.4f}{lo:>9.4f}{hi:>9.4f}")

    trials = sorted(by_trial)
    diffs = [by_trial[t]["thp"] - by_trial[t]["malloc"] for t in trials]
    m, sd, half, ci = S.mean_ci(diffs)
    _, _, tstat, df, pval = S.paired_t_test(diffs)
    print(f"\npaired per-trial deltas (thp - malloc): "
          f"{[round(d, 4) for d in diffs]}")
    print(f"mean paired delta = {m:+.4f} ms/hash (sd = {sd:.4f})")
    print(f"95% CI (Student t, df={df}) = "
          f"[{ci[0]:+.4f}, {ci[1]:+.4f}]")
    print(f"paired t = {tstat:+.4f} (df={df}), "
          f"two-tailed p-value = {pval:.6g}")
    print()
    print("THP memory probe (AnonHugePages) is reported by thp_bench; consult")
    print("the CSV probe_anon_hugepages_kb column for actual huge-page usage.")
    print("THP allocation effects depend on the kernel's THP policy, which is")
    print("recorded in metadata.txt (see thp_compare.slurm).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
