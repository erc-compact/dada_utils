#!/bin/bash
#SBATCH --nodes=1
#SBATCH --ntasks=1
#SBATCH --cpus-per-task=1
#SBATCH --mem=8G
#SBATCH --time=06:00:00
#SBATCH --output=%x-%j.out

# Merge all per-bridge filterbanks into one 4096-channel file, zeros
# where a bridge is missing. -F pins the top of the output band (MHz,
# highest channel center) in case the highest-frequency bridge itself
# is missing; 1711.791015625 is the MeerKAT L-band top for 4096
# channels. Typically submitted with
#   --dependency=afterany:<toybf8 job ids...>

D=/aphid/temp/compact/J1909_pointing1/fil8
M=/fred/oz500/users/vvenkatr/dada_utils/merge_filterbanks

# only merge complete files (modal size guards against a failed job)
SIZE=$(stat -c%s $D/J1909-3744_br*.fil | sort | uniq -c | sort -rn | head -1 | awk '{print $2}')
FILES=$(for f in $D/J1909-3744_br*.fil; do [ "$(stat -c%s $f)" = "$SIZE" ] && echo $f; done)
echo "merging $(echo "$FILES" | wc -l) bridges"
time $M -o $D/J1909-3744_pointing1_4096ch.fil -n 4096 -F 1711.791015625 $FILES
