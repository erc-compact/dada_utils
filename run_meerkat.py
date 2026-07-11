#!/usr/bin/env python3
"""Submit per-bridge distribute jobs to the meerkat capture servers.

Each bridge's capture files live wholly on ONE meerkat server, striped
over its two local disk arrays (/data/inner and /data/outer) as
time-overlapping counter files.  This driver reads one file inventory
per host (HOSTNAME.txt, one path per line, as produced by `find /data`
on that host), works out which host owns each requested bridge, and
submits one single-node MPI job per bridge pinned to that host with
`sbatch -p meerkat -w HOSTNAME`.  The job passes the inventory subset
to distribute_new via -F, which merge-reads the overlapping files.

Example:
  ./run_meerkat.py --lists '/aphid/temp/compact/meerkat*.txt' \
      --template bridge_02_new.conf --outdir /aphid/temp/compact/pointing1 \
      --bridges 02,03,10-11 --cores 13 --submit
"""

import argparse
import glob
import os
import re
import subprocess
import sys


def parse_bridges(spec, available):
    if spec == "all":
        return sorted(available)
    out = set()
    for part in spec.split(","):
        if "-" in part:
            a, b = part.split("-")
            out.update(range(int(a), int(b) + 1))
        else:
            out.add(int(part))
    return sorted(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lists", required=True,
                    help="glob of per-host inventory files, e.g. '/x/meerkat*.txt'; "
                         "the file stem is the Slurm node name")
    ap.add_argument("--template", required=True,
                    help="distribute config used as template; bridge, dest_dir and "
                         "checkpoint_file are rewritten per bridge")
    ap.add_argument("--outdir", required=True,
                    help="base output directory (per bridge: <outdir>/dada_brXX)")
    ap.add_argument("--bridges", default="all",
                    help="comma/range list, e.g. '02,03,10-13', or 'all' (default)")
    ap.add_argument("--cores", type=int, default=13,
                    help="MPI ranks per job = cores used per machine (default 13: "
                         "1 writer + 12 readers; the nodes have 16 cores)")
    ap.add_argument("--mem", default="200G", help="memory per job (default 200G)")
    ap.add_argument("--time", default="06:00:00", help="job time limit")
    ap.add_argument("--account", default="oz500")
    ap.add_argument("--partition", default="meerkat")
    ap.add_argument("--binary", default=None,
                    help="distribute_new binary (default: dir of this script)")
    ap.add_argument("--gapfill", default="random",
                    choices=["random", "nearest", "pseudo_noise"])
    ap.add_argument("--window", type=int, default=4, help="DADA buffers in RAM (-W)")
    ap.add_argument("--no-mask", action="store_true", help="do not write .mask files")
    ap.add_argument("--submit", action="store_true",
                    help="actually run sbatch (default: dry run, just write files)")
    args = ap.parse_args()

    binary = args.binary or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                         "distribute_new")
    template = open(args.template).read()
    m = re.search(r'tag\s*=\s*"([^"]+)"', template)
    if not m:
        sys.exit("no sourcedata.tag in template config")
    tag = m.group(1)

    # host -> inventory, bridge -> host
    inventories = {}
    bridge_host = {}
    bridge_files = {}
    for lst in sorted(glob.glob(args.lists)):
        host = os.path.splitext(os.path.basename(lst))[0]
        inventories[host] = lst
        pat = re.compile(r"_%s_(\d{2})_\d{2}_\d{4}\.zst$" % re.escape(tag))
        with open(lst) as f:
            for line in f:
                mm = pat.search(line.strip())
                if not mm:
                    continue
                br = int(mm.group(1))
                prev = bridge_host.get(br)
                if prev is not None and prev != host:
                    sys.exit(f"bridge {br:02d} appears on {prev} AND {host}; "
                             "one job per bridge cannot read both - split the run")
                bridge_host[br] = host
                bridge_files.setdefault(br, []).append(line.strip())
    if not bridge_host:
        sys.exit(f"no capture files for tag {tag} found in {args.lists}")

    bridges = parse_bridges(args.bridges, bridge_host.keys())
    missing = [b for b in bridges if b not in bridge_host]
    if missing:
        sys.exit(f"no files for bridge(s) {missing}; available: "
                 f"{sorted(bridge_host.keys())}")

    os.makedirs(args.outdir, exist_ok=True)
    print(f"tag {tag}: {len(bridge_host)} bridges in the inventories, "
          f"running {len(bridges)}")
    for br in bridges:
        host = bridge_host[br]
        work = os.path.join(args.outdir, f"br{br:02d}")
        dada = os.path.join(args.outdir, f"dada_br{br:02d}")
        os.makedirs(work, exist_ok=True)
        os.makedirs(dada, exist_ok=True)

        filelist = os.path.join(work, "files.txt")
        with open(filelist, "w") as f:
            f.write("\n".join(sorted(bridge_files[br])) + "\n")

        conf = re.sub(r"(?<![\w])bridge\s*=\s*\d+", f"bridge = {br}", template)
        conf = re.sub(r'dest_dir\s*=\s*"[^"]*"', f'dest_dir = "{dada}"', conf)
        conf = re.sub(r'checkpoint_file\s*=\s*"[^"]*"',
                      f'checkpoint_file = "{dada}/bridge_{br}.checkpoint"', conf)
        conf_path = os.path.join(work, f"bridge_{br:02d}.conf")
        open(conf_path, "w").write(conf)

        mask = "" if args.no_mask else "-M"
        script = f"""#!/bin/bash
#SBATCH -p {args.partition}
#SBATCH -A {args.account}
#SBATCH -w {host}
#SBATCH --nodes=1
#SBATCH --ntasks={args.cores}
#SBATCH --cpus-per-task=1
#SBATCH --mem={args.mem}
#SBATCH --time={args.time}
#SBATCH --job-name=dist-br{br:02d}
#SBATCH --output={work}/dist-br{br:02d}-%j.out
module load gcc/12.3.0 openmpi/4.1.5 2>/dev/null || module load OpenMPI/4.1.5-GCC-12.3.0
# single node: shared memory only, avoids mlx5 UD QP warnings/hangs
export OMPI_MCA_btl=self,vader OMPI_MCA_pml=ob1
time mpirun -n $SLURM_NTASKS {binary} -c {conf_path} -F {filelist} \\
    -q -v 1 -W {args.window} {mask} -g {args.gapfill}
"""
        sbatch_path = os.path.join(work, f"bridge_{br:02d}.sbatch")
        open(sbatch_path, "w").write(script)

        n = len(bridge_files[br])
        if args.submit:
            res = subprocess.run(["sbatch", "--parsable", sbatch_path],
                                 capture_output=True, text=True,
                                 env={k: v for k, v in os.environ.items()
                                      if k not in ("SBATCH_PARTITION", "SLURM_PARTITION")})
            if res.returncode:
                sys.exit(f"sbatch failed for bridge {br:02d}: {res.stderr}")
            print(f"bridge {br:02d}: {n:5d} files on {host} -> job {res.stdout.strip()}")
        else:
            print(f"bridge {br:02d}: {n:5d} files on {host} -> {sbatch_path} (dry run)")


if __name__ == "__main__":
    main()
