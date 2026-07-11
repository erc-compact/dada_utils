#!/bin/bash
#SBATCH --nodes=1
#SBATCH --ntasks=1
#SBATCH --cpus-per-task=1
#SBATCH --mem=8G
#SBATCH --time=04:00:00
#SBATCH --output=%x-%j.out

# One 8-bit total-intensity filterbank from one bridge's DADA files.
# Submit once per bridge:
#   sbatch -J toybf8-br02 toybf8_generic.sbatch 02
# Adjust BF and D for your data layout.

BR=$1
BF=/fred/oz500/users/vvenkatr/dada_utils/toy_beamformer
D=/aphid/temp/compact/J1909_pointing1   # <pointing dir>: dada_brXX/ inputs, fil8/ outputs

time $BF -b 8 -o $D/fil8/J1909-3744_br${BR}.fil $D/dada_br${BR}/*.dada
