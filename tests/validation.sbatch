#!/bin/bash
#SBATCH --job-name=mkt-dist-validate
#SBATCH --nodes=1
#SBATCH --ntasks=5
#SBATCH --cpus-per-task=1
#SBATCH --mem=8G
#SBATCH --time=00:30:00
#SBATCH --output=%x-%j.out

# submit from the tests directory:  sbatch validation.sbatch
# module names differ between the OzSTAR architectures - try the known spellings
if ! command -v mpicc >/dev/null 2>&1; then
    module load gcc/12.3.0 openmpi/4.1.5 2>/dev/null ||
        module load OpenMPI/4.1.5-GCC-12.3.0 2>/dev/null ||
        module load gcc openmpi 2>/dev/null
fi
command -v mpicc >/dev/null 2>&1 || { echo "no mpicc after module load"; module avail 2>&1 | grep -i openmpi; exit 1; }

bash "$SLURM_SUBMIT_DIR/run_validation.sh"
