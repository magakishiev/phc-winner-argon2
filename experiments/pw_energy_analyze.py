#!/usr/bin/env python3
"""Analyze PAIRS of Argon2 baselines and persistent-worker experimental builds.

Reads experiments/pw_energy_v2_results_<job>/paired_runs.csv (one row per timed
run) and reports, per metric: baseline vs optimized means, the paired
optimized-minus-baseline differences, mean, median, spread, the 95% confidence
interval of the mean using the correct Student t critical value, and the
two-tailed paired t p-value. Negative idle-corrected results are kept signed
and never clamped.

Energy caveats (kept explicit on purpose):
  * Every RAPL number is the TOTAL energy of both full physical CPU packages,
    measured over an exclusively reserved node. It is not process-attributable
    energy: it still includes kernel activity, idle leakage of every other
    core, and this harness's own non-hashing work.
  * Idle-corrected values are estimates formed by subtracting the pre-trial
    idle power (or the mean of the pre/post idle power, when both are
    recorded) from the raw reading. They are NOT total facility energy and do
    NOT remove the RAPL model uncertainty.
"""

import csv
import math
import sys
from pathlib import Path

import stats as S

J_PER_1000 = 1.0 / 400.0 / 1000.0


def parse_idle_file(path):
    """Return (domain_rates: {name: uJ/s}, total: uJ/s|None)."""
    rates = {}
    total = None
    if not path.exists():
        return rates, total
    for line in path.read_text().splitlines():
        line = line.strip()
        if line.startswith("idle_domain,"):
            _, name, val = line.split(",", 2)
            v = float(val)
            if name in rates or not math.isfinite(v) or v < 0:
                raise ValueError(f"invalid or duplicate idle domain: {name}")
            rates[name] = v
        elif line.startswith("idle_total,"):
            total = float(line.split(",", 1)[1])
    return rates, total


def paired_metrics(rows, expected_pairs=None):
    """Validate the pairing and return {round: {build: row}}, n_pairs."""
    n = len(rows)
    if n % 2 != 0:
        raise ValueError(f"odd number of timed runs: {n}")
    pairs = n // 2
    if expected_pairs is not None and pairs != expected_pairs:
        raise ValueError(
            f"expected exactly {expected_pairs} complete pairs, found {pairs} "
            f"({n} runs)")
    paired = {i: {} for i in range(pairs)}
    for r in rows:
        rd = int(r["round"])
        key = r["build"]
        if rd not in paired or key not in ("baseline", "pw") or key in paired[rd]:
            raise ValueError(f"bad round/build labels (round={r['round']})")
        if int(r["hashes"]) != 400:
            raise ValueError("hash count mismatch (expected 400)")
        if int(r["raw_uj"]) <= 0:
            raise ValueError("missing energy cannot be treated as 0")
        if len(set(r["rapl_domains"].split("+"))) != 2:
            raise ValueError(f"expected both package domains, got {r['rapl_domains']}")
        wall, ms = float(r["wall_s"]), float(r["ms_per_hash"])
        if not math.isfinite(wall) or not math.isfinite(ms) or wall <= 0 or ms <= 0:
            raise ValueError("invalid timing")
        if int(r["corrected_uj"]) != int(r["raw_uj"]) - int(r["idle_uj"]):
            raise ValueError("inconsistent corrected energy")
        paired[rd][key] = r
    if any(set(d) != {"baseline", "pw"} for d in paired.values()):
        raise ValueError("incomplete pairing")
    # Balanced AB/BA ordering: even rounds baseline-first, odd rounds pw-first.
    for rd, d in paired.items():
        p0 = [r for r in rows if int(r["round"]) == rd and r["position"] == "0"]
        p1 = [r for r in rows if int(r["round"]) == rd and r["position"] == "1"]
        if len(p0) != 1 or len(p1) != 1:
            raise ValueError(f"round {rd}: expected one run per position")
        expected_first = "baseline" if rd % 2 == 0 else "pw"
        if p0[0]["build"] != expected_first or p1[0]["build"] == expected_first:
            raise ValueError(f"round {rd}: AB/BA ordering not balanced")
        if d["baseline"]["digest"] != d["pw"]["digest"]:
            raise ValueError(f"digest mismatch in round {rd}")
    return paired, pairs


def report_metric(label, a, b, unit, kind):
    """a,b are paired values (optimized value b_i, baseline value a_i)."""
    pairs = len(a)
    if len(b) != pairs:
        raise ValueError("length mismatch")
    diffs = [y - x for x, y in zip(a, b)]
    m, sd, half, ci = S.mean_ci(diffs)
    bmean, bmed, bsd, _, bmin, bmax = S.describe(a)
    pmean, pmed, psd, _, pmin, pmax = S.describe(b)
    _, _, tstat, df, pval = S.paired_t_test(diffs)
    print(f"{label} [{unit}] ({kind}):")
    print(f"  n_pairs={pairs}")
    print(f"  baseline:  mean={bmean:.5f} median={bmed:.5f} sd={bsd:.5f} "
          f"spread={bmin:.5f}..{bmax:.5f}")
    print(f"  optimized: mean={pmean:.5f} median={pmed:.5f} sd={psd:.5f} "
          f"spread={pmin:.5f}..{pmax:.5f}")
    print(f"  paired optimized-minus-baseline diffs = "
          f"{', '.join(f'{d:+.5f}' for d in diffs)}")
    print(f"  mean paired delta = {m:+.5f}  (sd of diffs = {sd:.5f})")
    print(f"  95% CI (Student t, df={df}) = "
          f"[{ci[0]:+.5f}, {ci[1]:+.5f}]  halfwidth = {half:.5f}")
    print(f"  paired t = {tstat:+.4f} (df={df}), two-tailed p-value = {pval:.6g}")
    if kind == "timing":
        print(f"  time change = {100.0 * m / bmean:+.2f}% of baseline")
    else:
        print("  whole-package / reserved-node RAPL; NOT causal energy attribution.")
    if pval >= 0.05:
        print("  uncertainty includes zero -> no demonstrated difference.")
    elif m < 0:
        print("  statistically significant SAVING (optimized lower than baseline).")
    else:
        print("  statistically significant INCREASE (optimized higher than baseline).")
    print()
    return diffs


def main():
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(".")
    expected_pairs = int(sys.argv[2]) if len(sys.argv) > 2 else None
    with (root / "paired_runs.csv").open(newline="") as f:
        rows = list(csv.DictReader(f))
    paired, pairs = paired_metrics(rows, expected_pairs)

    print("Aion Argon2id persistent-worker energy experiment (v2, EXCLUSIVE node)")
    if expected_pairs == 2:
        print("SMOKE TEST ONLY: do not use as final effect estimate")
    print("One experimental unit = 400 hashes, fixed t=3 m=65536KiB p=4.")
    print(f"{pairs} paired rounds (balanced AB/BA).")
    print("Energy = BOTH FULL CPU PACKAGE RAPL domains over the reserved node.")
    print("Idle-corrected values: raw minus pre-trial (or mean pre/post) idle power.")
    print("Negative corrected values are NOT forced to zero.")
    print()

    idle_before_rates, idle_before_total = parse_idle_file(root / "idle_before.txt")
    idle_after_rates, idle_after_total = parse_idle_file(root / "idle_after.txt")
    domains = set(rows[0]["rapl_domains"].split("+"))
    if any(set(r["rapl_domains"].split("+")) != domains for r in rows):
        raise ValueError("RAPL domains changed between runs")
    if expected_pairs in (2, 16) and (set(idle_before_rates) != domains or set(idle_after_rates) != domains):
        raise ValueError("missing or mismatched pre/post idle domains")
    if idle_before_rates and idle_after_rates and (set(idle_before_rates) != domains or set(idle_after_rates) != domains):
        raise ValueError("idle domain mismatch")
    if idle_before_total is not None or idle_after_total is not None:
        bt = idle_before_total if idle_before_total is not None else float("nan")
        at = idle_after_total if idle_after_total is not None else float("nan")
        drift = ""
        if idle_before_total is not None and idle_after_total is not None:
            drift = f" (drift {(at - bt):+.0f} uJ/s)"
        print(f"Idle package power: before={bt:.0f} uJ/s, after={at:.0f} uJ/s{drift}")
        print()

    order = list(range(pairs))

    # 1. Timing.
    a_ms = [float(paired[i]["baseline"]["ms_per_hash"]) for i in order]
    b_ms = [float(paired[i]["pw"]["ms_per_hash"]) for i in order]
    report_metric("Time per hash", a_ms, b_ms, "ms/hash", "timing")

    # 2. Raw two-package package energy, kept fully separate from estimates.
    a_raw = [float(paired[i]["baseline"]["raw_uj"]) * J_PER_1000 for i in order]
    b_raw = [float(paired[i]["pw"]["raw_uj"]) * J_PER_1000 for i in order]
    report_metric("Raw package energy (both packages, whole node)",
                  a_raw, b_raw, "J / 1000 hashes", "rapl")

    # 3. Idle-corrected using the pre-trial idle rate (as stored in the CSV).
    a_cor = [float(paired[i]["baseline"]["corrected_uj"]) * J_PER_1000 for i in order]
    b_cor = [float(paired[i]["pw"]["corrected_uj"]) * J_PER_1000 for i in order]
    report_metric("Idle-corrected package energy (pre-trial idle rate)",
                  a_cor, b_cor, "J / 1000 hashes", "rapl")

    # 4. Idle-corrected using the MEAN of the pre- and post-trial per-domain
    # idle rates, reported separately from (3) and from the raw total in (2).
    if idle_before_rates and idle_after_rates:
        names = domains
        if names:
            a_cor2 = []
            b_cor2 = []
            for i in order:
                wall_b = float(paired[i]["baseline"]["wall_s"])
                wall_p = float(paired[i]["pw"]["wall_s"])
                rate = sum(
                    0.5 * (idle_before_rates[n] + idle_after_rates[n]) for n in names
                )
                a_cor2.append(
                    (float(paired[i]["baseline"]["raw_uj"]) - rate * wall_b) * J_PER_1000
                )
                b_cor2.append(
                    (float(paired[i]["pw"]["raw_uj"]) - rate * wall_p) * J_PER_1000
                )
            report_metric(
                "Idle-corrected package energy (mean pre/post idle rate)",
                a_cor2, b_cor2, "J / 1000 hashes", "rapl")

    print("Limitations:")
    print("  - Exclusive-node two-package RAPL is NOT total facility energy and")
    print("    does NOT eliminate RAPL model uncertainty (counter range, kernel")
    print("    and I/O activity, idle leakage, frequency and temperature drift).")
    print("  - An energy difference is credible only if reproducible across")
    print("    independent jobs and attributable after the caveats above.")
    print("  - The pairs come from ONE job; CPU frequency and idle-power drift")
    print("    may violate the independent-pair assumption.")

    return 0


if __name__ == "__main__":
    sys.exit(main())
