#!/usr/bin/env python3
"""Read any Slurm job ID; report available physical fields and a conditional footprint.
Offline snapshots and paired measurements are optional, not silently synthesized."""
import argparse, csv, json, math, re, statistics, subprocess
from pathlib import Path
BASE = Path(__file__).resolve().parent
FIELDS = ["JobIDRaw","JobName","State","ElapsedRaw","AllocCPUS","AllocNodes","NodeList","Partition","ReqMem","MaxRSS","ConsumedEnergyRaw"]
def valid_id(s):
    if not re.fullmatch(r"[0-9]+(?:_[0-9]+)?",s): raise argparse.ArgumentTypeError("expected numeric Slurm job ID (or array task ID)")
    return s
def num(s):
    try:
        v=float(s)
        return v if math.isfinite(v) and v>=0 else None
    except (TypeError,ValueError): return None
def records(job, online, directory):
    path=directory/"accounting.csv"
    if not online and path.exists():
        with path.open() as f:
            found=[r for r in csv.DictReader(f) if r["JobIDRaw"].split(".")[0]==job]
        if found: return found,"offline accounting snapshot"
    cp=subprocess.run(["sacct","-n","-P","-j",job,"--format="+",".join(FIELDS)],capture_output=True,text=True,check=True)
    found=[dict(zip(FIELDS,line.split("|"))) for line in cp.stdout.splitlines() if line.strip()]
    return found,"live sacct"
def paired(path,pue,grid,dimm_w,fabric_w,storage_w,embodied_g_s):
    groups={}
    with path.open() as f:
        for r in csv.DictReader(f):
            h=int(r["hashes"]); wall=float(r["wall_s"]); raw=float(r["raw_uj"])/1e6
            if h<=0 or wall<=0 or raw<0: raise ValueError("invalid trial")
            round_id=int(r["round"]); build=r["build"]; block=groups.setdefault(round_id,{})
            if build in block: raise ValueError("duplicate arm in pair")
            block[build]=(1000*wall/h,1000*raw/h,int(r["position"]),r["digest"],h)
    if not groups or any(set(g)!={"baseline","pw"} for g in groups.values()): raise ValueError("incomplete pairs")
    if len({v[3] for g in groups.values() for v in g.values()})!=1: raise ValueError("digest mismatch")
    if any({v[2] for v in g.values()}!={0,1} for g in groups.values()): raise ValueError("invalid positions")
    if any(g["baseline"][4]!=g["pw"][4] for g in groups.values()): raise ValueError("unequal paired workloads")
    k=pue*grid/3.6e6
    idle_path=path.with_name("idle.csv")
    idle=None
    if idle_path.exists():
        with idle_path.open() as f: idle=statistics.mean(float(r["total_w"]) for r in csv.DictReader(f))
    def measures(v):
        tm,raw=v[:2]
        return {"seconds_per_FU":tm,"raw_package_J_per_FU":raw,
                "corrected_package_J_per_FU":None if idle is None else raw-idle*tm,
                "conditional_reserved_g_per_FU":k*(raw+(dimm_w+fabric_w+storage_w)*tm)+embodied_g_s*tm}
    result={"paired_rounds":len(groups),"AB_rounds":sum(g["baseline"][2]==0 for g in groups.values()),"BA_rounds":sum(g["pw"][2]==0 for g in groups.values()),"idle_W":idle,"metrics":{}}
    for metric in measures(next(iter(groups.values()))["baseline"]):
        b=[measures(g["baseline"])[metric] for g in groups.values()]
        a=[measures(g["pw"])[metric] for g in groups.values()]
        if b[0] is None: continue
        deltas=[x-y for x,y in zip(b,a)]
        result["metrics"][metric]={"baseline":statistics.mean(b),"optimized":statistics.mean(a),"saving":statistics.mean(deltas),"paired_sd":statistics.stdev(deltas) if len(deltas)>1 else None}
    return result
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("job_id",type=valid_id); p.add_argument("--data",type=Path,default=BASE/"data")
    p.add_argument("--online",action="store_true",help="force live sacct")
    p.add_argument("--pue",type=float,default=1.10);p.add_argument("--grid",type=float,default=123)
    p.add_argument("--ram-w",type=float,default=.3725*256);p.add_argument("--fabric-w",type=float,default=253*12/354)
    p.add_argument("--storage-w",type=float,default=5.06);p.add_argument("--embodied-kg",type=float,default=1200+72+29.7)
    p.add_argument("--years",type=float,default=5);p.add_argument("--node-w",type=float,help="user-supplied substitute IT W per allocated node if no energy")
    a=p.parse_args()
    if any(not math.isfinite(x) or x<0 for x in (a.grid,a.ram_w,a.fabric_w,a.storage_w,a.embodied_kg)) or not math.isfinite(a.pue) or a.pue<1 or a.years<=0 or not math.isfinite(a.years) or (a.node_w is not None and (not math.isfinite(a.node_w) or a.node_w<0)): p.error("invalid factor")
    try:
        rs,origin=records(a.job_id,a.online,a.data)
        rec=next((r for r in rs if r["JobIDRaw"]==a.job_id),None)
        if rec is None: raise ValueError("job allocation record not found")
        sec=num(rec.get("ElapsedRaw")); nodes=num(rec.get("AllocNodes")); energy=num(rec.get("ConsumedEnergyRaw"))
        if energy==0: energy=None # zero is ambiguous on installations with unavailable accounting
        typ="scheduler energy (scope depends on site)" if energy is not None else "unavailable"
        if energy is None and a.node_w is not None and sec is not None and nodes:
            energy=sec*nodes*a.node_w;typ="user-supplied node-power substitute, not a reading"
        k=a.pue*a.grid/3.6e6
        out={"source":origin,"allocation":rec,"step_records":[r for r in rs if r is not rec],"energy_J":energy,"energy_type":typ,
             "operational_g":None if energy is None else energy*k,
             "note":"Do not sum parent and steps. A job ID alone does not determine delivered work, data movement, node-energy scope, or embodied allocation. Unknown is not zero."}
        path=a.data/a.job_id/"paired_runs.csv"
        if path.exists():
            out["paired"]=paired(path,a.pue,a.grid,a.ram_w,a.fabric_w,a.storage_w,a.embodied_kg*1000/(a.years*365.25*86400))
            out["paired_scope"]="paired benchmark CSV; reservation scenario assumes full node, released at completion; not a whole-job meter"
        print(json.dumps(out,indent=2))
    except (OSError,ValueError,KeyError,subprocess.CalledProcessError) as e:
        p.exit(2,f"Cannot retrieve/analyse job {a.job_id}: {e}\n")
if __name__=="__main__": main()
