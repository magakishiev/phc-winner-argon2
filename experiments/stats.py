#!/usr/bin/env python3
"""Small statistics helpers for the Argon2 HPC experiment analyzers.

Implements the two-sided Student t confidence interval and the two-sided
p-value without external dependencies (no numpy/scipy), so the analyzers run
on the compute node. The Student t survival function is evaluated through the
regularized incomplete beta function (Numerical Recipes betai/betacf), which
is accurate to ~1e-12 for the degrees of freedom used here.
"""

import math
import statistics as st


def _betacf(a, b, x):
    """Continued-fraction evaluation of the regularized incomplete beta I_x."""
    MAXIT = 200
    EPS = 3.0e-12
    FPMIN = 1.0e-300
    qab = a + b
    qap = a + 1.0
    qam = a - 1.0
    c = 1.0
    d = 1.0 - qab * x / qap
    if abs(d) < FPMIN:
        d = FPMIN
    d = 1.0 / d
    h = d
    for m in range(1, MAXIT + 1):
        m2 = 2 * m
        aa = m * (b - m) * x / ((qam + m2) * (a + m2))
        d = 1.0 + aa * d
        if abs(d) < FPMIN:
            d = FPMIN
        c = 1.0 + aa / c
        if abs(c) < FPMIN:
            c = FPMIN
        d = 1.0 / d
        h *= d * c
        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2))
        d = 1.0 + aa * d
        if abs(d) < FPMIN:
            d = FPMIN
        c = 1.0 + aa / c
        if abs(c) < FPMIN:
            c = FPMIN
        d = 1.0 / d
        delta = d * c
        h *= delta
        if abs(delta - 1.0) < EPS:
            break
    return h


def _betai(a, b, x):
    """Regularized incomplete beta function I_x(a, b), x in [0, 1]."""
    if x <= 0.0:
        return 0.0
    if x >= 1.0:
        return 1.0
    bt = math.exp(
        math.lgamma(a + b)
        - math.lgamma(a)
        - math.lgamma(b)
        + a * math.log(x)
        + b * math.log1p(-x)
    )
    if x < (a + 1.0) / (a + b + 2.0):
        return bt * _betacf(a, b, x) / a
    return 1.0 - bt * _betacf(b, a, 1.0 - x) / b


def t_pvalue(t, df):
    """Two-tailed p-value for a Student t statistic with df degrees of freedom."""
    t = abs(t)
    if df <= 0.0:
        return 0.0
    x = df / (df + t * t)
    return _betai(df / 2.0, 0.5, x)


def t_crit(tail_prob, df):
    """Critical t for a two-sided test: t where P(|T| > t) == 2*tail_prob."""
    target = 2.0 * tail_prob
    lo, hi = 0.0, 100.0
    for _ in range(200):
        mid = 0.5 * (lo + hi)
        if t_pvalue(mid, df) > target:
            lo = mid
        else:
            hi = mid
    return 0.5 * (lo + hi)


def t_statistic(mean_diff, sd_diff, n):
    """t = mean/(sd/sqrt(n)); the sd of paired diffs is the standard error
    denominator, so no separate SEM is needed."""
    if sd_diff == 0.0:
        if mean_diff > 0.0:
            return float("inf")
        if mean_diff < 0.0:
            return float("-inf")
        return 0.0
    return mean_diff / (sd_diff / math.sqrt(n))


def paired_t_test(diffs):
    """(mean, sd, t, df, two-tailed p-value) for a paired sample."""
    n = len(diffs)
    if n < 2:
        raise ValueError(f"need at least 2 paired values, not {n}")
    sd = st.stdev(diffs)
    m = st.mean(diffs)
    t = t_statistic(m, sd, n)
    return m, sd, t, n - 1, t_pvalue(t, n - 1)


def mean_ci(diffs, alpha=0.05):
    """(mean, sd, halfwidth, (lo, hi)) of the 95% CI of the mean of paired diffs.

    Uses the Student t critical value for df = len(diffs) - 1, which is the
    correct small-sample interval (the normal 1.96 is only valid asymptotically).
    """
    n = len(diffs)
    if n < 2:
        raise ValueError(f"need at least 2 paired values, not {n}")
    sd = st.stdev(diffs)
    half = t_crit(alpha / 2.0, n - 1) * sd / math.sqrt(n)
    m = st.mean(diffs)
    return m, sd, half, (m - half, m + half)


def describe(values):
    """(mean, median, sd, spread_sd, lo, hi) of a sample."""
    values = list(values)
    n = len(values)
    if n == 0:
        raise ValueError("empty sample")
    sd = st.stdev(values) if n >= 2 else 0.0
    return (
        st.mean(values),
        st.median(values),
        sd,
        max(values) - min(values),
        min(values),
        max(values),
    )


if __name__ == "__main__":
    # Sanity checks against known Student t values.
    checks = [
        (5, 0.025, 2.5706),    # df=5, 95% two-sided
        (15, 0.025, 2.1314),   # df=15, 95% two-sided
        (9, 0.025, 2.2622),    # df=9
        (30, 0.025, 2.0423),   # df=30
    ]
    for df, tail, known in checks:
        got = t_crit(tail, df)
        print(f"df={df:>2} t_crit={got:.4f} (known ~{known}) ok={abs(got-known) < 0.005}")
    for df, t in [(15, 2.1314), (5, 2.5706), (30, 2.0423)]:
        p = t_pvalue(t, df)
        print(f"df={df:>2} p(t={t:.4f})={p:.4f} (expect ~0.05)")
