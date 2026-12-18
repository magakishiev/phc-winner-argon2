#!/usr/bin/env python3
"""Aggregates the persistent-workers experiment CSV rows into a comparison.

Reads experiments/pw_results_<job>/summary.csv (one row per timed run,
produced by experiments/pw_bench.slurm) and prints per-build aggregates and
the paired per-round delta with the mean, median, spread, 95% Student t
confidence interval and two-tailed paired t p-value. The CSVs are the raw
evidence; this script summarizes them and does not decide whether any speedup
is real.
"""

import csv
import sys
import os

import stats as S


def main(dirpath):
    path = os.path.join(dirpath, "summary.csv")
    if not os.path.exists(path):
        print(f"error: {path} not found", file=sys.stderr)
        return 1
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        print("error: summary.csv is empty", file=sys.stderr)
        return 1

    per = {}
    rounds = {}
    for r in rows:
        per.setdefault(r["build"], []).append(float(r["per_hash_ms"]))
        rounds.setdefault(r["round"], {})[r["build"]] = float(r["per_hash_ms"])

    print(f"File: {path}  ({len(rows)} timed runs of 400 hashes)")
    print(f"{'build':<10}{'n':>3}{'mean ms':>10}{'median ms':>11}"
          f"{'sd ms':>9}{'min ms':>9}{'max ms':>9}")
    for b in sorted(per):
        mean, med, sd, spread, lo, hi = S.describe(per[b])
        print(f"{b:<10}{len(per[b]):>3}{mean:>10.4f}{med:>11.4f}"
              f"{sd:>9.4f}{lo:>9.4f}{hi:>9.4f}")

    if "baseline" in per and "pw" in per:
        base = per["baseline"]
        pw = per["pw"]
        bmean, bmed, bsd, _, blo, bhi = S.describe(base)
        pmean, pmed, psd, _, plo, phi = S.describe(pw)
        print(f"\nbaseline:  mean={bmean:.4f} median={bmed:.4f} sd={bsd:.4f} "
              f"spread={blo:.4f}..{bhi:.4f} ms/hash")
        print(f"pw       :  mean={pmean:.4f} median={pmed:.4f} sd={psd:.4f} "
              f"spread={plo:.4f}..{phi:.4f} ms/hash")
        print(f"mean delta (pw - baseline) = {pmean - bmean:+.4f} ms/hash "
              f"({(pmean / bmean - 1) * 100:+.2f}%)")

        deltas = []
        for rnd in sorted(rounds, key=int):
            rd = rounds[rnd]
            if "baseline" in rd and "pw" in rd:
                deltas.append(rd["pw"] - rd["baseline"])
        if deltas:
            m, sd, half, ci = S.mean_ci(deltas)
            _, _, tstat, df, pval = S.paired_t_test(deltas)
            print(f"paired per-round deltas (pw - baseline): "
                  f"{[round(d, 4) for d in deltas]}")
            print(f"mean paired delta = {m:+.4f} ms/hash (sd = {sd:.4f})")
            print(f"95% CI (Student t, df={df}) = "
                  f"[{ci[0]:+.4f}, {ci[1]:+.4f}]")
            print(f"paired t = {tstat:+.4f} (df={df}), "
                  f"two-tailed p-value = {pval:.6g}")

        print("\nRaw measurement only. Do not claim a speedup without further")
        print("analysis: node noise, run-to-run variance, more jobs, and the")
        print("uncertainty quantified above.")

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "."))
