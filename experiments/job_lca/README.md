# Job-ID inventory and conditional LCA helper

Python 3.8+ only; no dependencies. Run from repository root:

    python3 experiments/job_lca/job_lca.py 16656507
    python3 experiments/job_lca/job_lca.py 16228860
    python3 experiments/job_lca/job_lca.py 123456 --online

The first command reads the bundled accounting snapshot and paired trial CSV and independently reproduces time, raw package energy, mean-pre/post idle-corrected energy, and full-node reservation scenario grams per 1,000 hashes. Expected baseline/optimized: 35.8291/34.8192 s, 6919.555/6726.404 J raw, 537.670/524.398 J corrected, 0.702410/0.682683 g scenario. The second reports missing scheduler energy honestly. Unknown IDs query live Slurm; if no cluster/record is accessible, it exits with an explanation. The program does not infer a functional unit or a paired experiment for an unknown job ID. It reports job-level operational carbon only if a scheduler energy reading or an explicitly supplied substitute (--node-w) exists. Slurm's energy field scope depends on installation; job vs step records are not added. The offline CSV is a normalized transcription of the included accounting-original.txt plus recorded requested memory; blank fields mean unknown, not zero. Job IDs are historical; no HPC job is submitted.

Factors for paired Aion scenario (change explicitly using flags): PUE 1.10, 123 g/kWh domestic generation scenario, 256 GB x 0.3725 W/GB external RAM, 12 x 253 W / 354 nodes fabric, 5.06 W per-node disk-equivalent, 1,301.7 kg proxy embodied per node including server, network and external storage equivalent, 5 years. These are assumptions, not Aion meters. No facility construction estimate. The paired output is not the whole job's energy or causal task energy. Statistical CIs in the paper are derived from paired differences, not from individual hashes.

The old paired/THP data and separate THP v2 CSV are supplied for inspection and the original experiment-specific analyzers, not silently interpreted as the new matched primary trial. The supplied records retain measured commit fc05fae797587fad6b289c1e5a3463ae38af53f3; this helper was created afterward and must be committed separately. It does not change benchmark binaries.
