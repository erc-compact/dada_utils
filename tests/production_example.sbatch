#!/bin/bash
#SBATCH --job-name=distribute-br02
#SBATCH --nodes=1
#SBATCH --ntasks=13            # 1 writer + 12 readers (one per rx stream)
#SBATCH --cpus-per-task=1
#SBATCH --mem=160G             # > window_files x timestamp_per_dada_file x ts_size
#SBATCH --time=08:00:00
#SBATCH --output=%x-%j.out

# Example production job for one bridge. Adjust the config path, the
# memory request (see README.md) and the partition/account for
# your cluster. Everything must stay on ONE node (shared-memory
# window), hence --nodes=1.

module load gcc/12.3.0 openmpi/4.1.5 2>/dev/null || module load OpenMPI/4.1.5-GCC-12.3.0

REPO=/fred/oz500/users/vvenkatr/dada_utils

mpirun -n "$SLURM_NTASKS" "$REPO/distribute_new" \
    -c "$REPO/examples/bridge_02.conf" \
    -C "$SLURM_SUBMIT_DIR/bridge_02.checkpoint" \
    -W 4
