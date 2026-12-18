#!/usr/bin/env python3
"""Choose four fixed logical CPUs for the hashing workload.

Preference (where feasible): four logical CPUs on four DISTINCT physical cores
within ONE NUMA node, one logical CPU per core (the first logical CPU of each
core), using lscpu topology. Fails explicitly if four physical cores in one NUMA node cannot be verified.

Usage: choose_cpus.py <allowed-cpu-list>   e.g. "0-63,64,70"
Prints a comma-separated list of four CPU ids.
"""

import subprocess
import sys
from collections import defaultdict


def expand(spec):
    out = set()
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            for i in range(int(lo), int(hi) + 1):
                out.add(i)
        else:
            out.add(int(part))
    return out


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit("usage: choose_cpus.py allowed-list [requested-list]")
    allowed = expand(sys.argv[1])
    requested = expand(sys.argv[2]) if len(sys.argv) == 3 else None
    if requested is not None and (len(requested) != 4 or not requested <= allowed):
        raise SystemExit("ERROR: requested CPUs must be four allowed CPUs")
    raw = subprocess.check_output(["lscpu", "-p=CPU,CORE,SOCKET,NODE"],
                                  universal_newlines=True, timeout=10)
    rows = {}
    for line in raw.splitlines():
        if line.startswith("#"):
            continue
        try:
            cpu, core, sock, node = map(int, line.split(","))
        except ValueError:
            continue
        if cpu in allowed and min(cpu, core, sock, node) >= 0:
            rows[cpu] = (sock, core, node)
    if requested is not None:
        if not requested <= rows.keys():
            raise SystemExit("ERROR: topology unavailable for requested CPUs")
        selected = sorted(requested)
    else:
        by_node = defaultdict(dict)
        for cpu, (sock, core, node) in sorted(rows.items()):
            by_node[node].setdefault((sock, core), cpu)
        selected = next((sorted(cpus.values())[:4] for _, cpus in sorted(by_node.items())
                         if len(cpus) >= 4), [])
    if (len(selected) != 4 or len({rows[c][:2] for c in selected}) != 4
            or len({rows[c][2] for c in selected}) != 1):
        raise SystemExit("ERROR: need four distinct physical cores within one NUMA node")
    print(",".join(map(str, selected)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
