#!/bin/bash
# Full validation of distribute_new on synthetic SPEAD data.
#
#   usage: run_validation.sh [workdir]
#
# Generates synthetic datasets (clean, duplicates, gaps, short last
# file, zstd-seekable) and checks every output payload against the
# generator's manifest (an oracle independent of the code under test).
#
# If OLD_REPO points at a checkout of the original
# meerkat_data_distribution code (containing distribute.c), the
# original is also built and the reference outputs are additionally
# required to be byte-identical to it, as in the original validation.
# Suitable for interactive use or sbatch (see validation.sbatch).

set -u

NEW=$(cd "$(dirname "$0")/.." && pwd)
WORK=${1:-$NEW/tests/validation_run}
GEN="$NEW/tests/generate_fake_spead.py"
VERIFY="$NEW/tests/verify_dada.py"

PASS=0
FAIL=0
note() { echo; echo "=== $* ==="; }
result() { # result <name> <0|nonzero>
    if [ "$2" -eq 0 ]; then echo "PASS: $1"; PASS=$((PASS + 1));
    else echo "FAIL: $1"; FAIL=$((FAIL + 1)); fi
}

# The new code intentionally increments FILE_NUMBER in the DADA header
# (the original left it at 0 for every file), so headers are compared
# with that one field normalized; the data region is compared exactly.
cmp_dada() { # cmp_dada <ref_file> <test_file>
    [ -e "$2" ] || return 1
    cmp -s <(head -c 4096 "$1" | sed 's/FILE_NUMBER  [0-9]*/FILE_NUMBER  #/') \
           <(head -c 4096 "$2" | sed 's/FILE_NUMBER  [0-9]*/FILE_NUMBER  #/') || return 1
    cmp -s "$1" "$2" 4096 4096
}

cmp_dirs() { # cmp_dirs <ref_dir> <test_dir>  -> 0 if same set of identical .dada files
    local ref="$1" test="$2" rc=0 n=0
    for f in "$ref"/*.dada; do
        [ -e "$f" ] || { rc=1; break; }
        n=$((n + 1))
        cmp_dada "$f" "$test/$(basename "$f")" || { echo "  differs: $(basename "$f")"; rc=1; }
    done
    local m
    m=$(ls "$test"/*.dada 2>/dev/null | wc -l)
    [ "$m" -eq "$n" ] || { echo "  file count differs: $n vs $m"; rc=1; }
    return $rc
}

if ! command -v mpicc >/dev/null 2>&1; then
    module load gcc/12.3.0 openmpi/4.1.5 2>/dev/null ||
        module load OpenMPI/4.1.5-GCC-12.3.0 2>/dev/null ||
        module load gcc openmpi 2>/dev/null
fi
command -v mpicc >/dev/null 2>&1 || { echo "mpicc not found"; exit 1; }
MPIRUN="mpirun --oversubscribe"

rm -rf "$WORK"
mkdir -p "$WORK"
cd "$WORK"

note "building the new code"
make -C "$NEW" >/dev/null || { echo "build of new code failed"; exit 1; }

HAVE_OLD=0
if [ -n "${OLD_REPO:-}" ] && [ -e "$OLD_REPO/distribute.c" ]; then
    note "building the original code (reference; O_DIRECT stripped for portability)"
    sed 's/O_DIRECT | O_RDONLY/O_RDONLY/g' "$OLD_REPO/distribute.c" > distribute_old_nodirect.c
    gcc -O3 -g -std=gnu17 -fopenmp -I"$OLD_REPO" -I"$OLD_REPO/include" -I"$NEW/include" -DXXH_INLINE_ALL \
        distribute_old_nodirect.c "$OLD_REPO/libdistribute.c" "$OLD_REPO/zstdseek_decompress.c" \
        "$OLD_REPO/seekable_decompression.c" -lncurses -lconfig -lzstd -lm -o distribute_old \
        || { echo "build of original code failed"; exit 1; }
    HAVE_OLD=1
else
    note "OLD_REPO not set (or has no distribute.c): using single-rank distribute_new,"
    echo "     verified against the generator oracle, as the reference instead"
fi

OLD="$WORK/distribute_old -N -v 1"
NEWBIN="$NEW/distribute_new"

note "generating synthetic datasets"
python3 "$GEN" --outdir spead_clean --config-out clean.conf --dest-dir unused
python3 "$GEN" --outdir spead_dups --config-out dups.conf --dest-dir unused --dup-fraction 0.05
python3 "$GEN" --outdir spead_gaps --config-out gaps.conf --dest-dir unused --drop-fraction 0.02
python3 "$GEN" --outdir spead_short --config-out short.conf --dest-dir unused --end-ts-id 1060
python3 "$GEN" --outdir spead_zst --config-out zst.conf --dest-dir unused --compress

if [ $HAVE_OLD -eq 1 ]; then
    note "reference: original code on the clean/short datasets"
    mkdir -p old_clean old_short
    OMP_NUM_THREADS=4 $OLD -c clean.conf -o "$WORK/old_clean" >/dev/null
    OMP_NUM_THREADS=4 $OLD -c short.conf -o "$WORK/old_short" >/dev/null
    result "original code produced reference output" \
        $([ "$(ls old_clean/*.dada | wc -l)" -eq 4 ] && [ "$(ls old_short/*.dada | wc -l)" -eq 4 ]; echo $?)
else
    note "reference: distribute_new single rank on the clean/short datasets"
    mkdir -p old_clean old_short
    $NEWBIN -c clean.conf -o "$WORK/old_clean" -q -v 1 >/dev/null
    $NEWBIN -c short.conf -o "$WORK/old_short" -q -v 1 >/dev/null
fi
python3 "$VERIFY" spead_clean/manifest.json old_clean >/dev/null
result "reference (clean) verified against expected payloads" $?
python3 "$VERIFY" spead_short/manifest.json old_short >/dev/null
result "reference (short) verified against expected payloads" $?

note "T1: new code, single rank"
mkdir -p new_t1 && $NEWBIN -c clean.conf -o "$WORK/new_t1" -q -v 1 >/dev/null
cmp_dirs old_clean new_t1; result "T1 single rank matches reference" $?

note "T2: new code, 5 MPI ranks (1 writer + 4 readers)"
mkdir -p new_t2 && $MPIRUN -n 5 $NEWBIN -c clean.conf -o "$WORK/new_t2" -q -v 1 >/dev/null
cmp_dirs old_clean new_t2; result "T2 five ranks byte-identical" $?

note "T3: stress - window of 1 file, 1 MiB pool (forces pooling + backpressure)"
mkdir -p new_t3 && $MPIRUN -n 5 $NEWBIN -c clean.conf -o "$WORK/new_t3" -q -v 1 -W 1 -P 1 >/dev/null
cmp_dirs old_clean new_t3; result "T3 tiny window byte-identical" $?

note "T4: zstd-seekable input (compare against the plain-input output)"
mkdir -p new_t4 && $MPIRUN -n 5 $NEWBIN -c zst.conf -o "$WORK/new_t4" -q -v 1 >/dev/null
cmp_dirs old_clean new_t4; result "T4 zst input byte-identical" $?

note "T5: duplicate packets (cross-stream retransmits; the original code drops a
     thread-timing-dependent handful of tail packets on this dataset and random-fills
     them - its output is not run-to-run identical - so verify against the generator)"
mkdir -p new_t5 && $MPIRUN -n 5 $NEWBIN -c dups.conf -o "$WORK/new_t5" -q -v 1 >/dev/null
python3 "$VERIFY" spead_dups/manifest.json new_t5
result "T5 duplicates deduplicated, all payloads match the generator" $?

note "T6: dropped packets (gap fill; original is randomized here, so verify positions instead)"
EXPECT=$(python3 -c "import json;print(json.load(open('spead_gaps/manifest.json'))['packets_dropped_in_range'])")
mkdir -p new_t6 && $MPIRUN -n 5 $NEWBIN -c gaps.conf -o "$WORK/new_t6" -q -v 1 >/dev/null
python3 "$VERIFY" --expect "$EXPECT" spead_gaps/manifest.json new_t6
result "T6 gaps: all present payloads correct, $EXPECT gap-filled" $?

note "T7: short last DADA file (time range not divisible by timestamps per file)"
mkdir -p new_t7 && $MPIRUN -n 5 $NEWBIN -c short.conf -o "$WORK/new_t7" -q -v 1 >/dev/null
cmp_dirs old_short new_t7; result "T7 short last file byte-identical" $?

note "T8: checkpoint/resume (start from round 2)"
mkdir -p new_t8 && echo 2 > ckpt_resume
$MPIRUN -n 5 $NEWBIN -c clean.conf -o "$WORK/new_t8" -C ckpt_resume -q -v 1 >/dev/null
RC=0
[ "$(ls new_t8/*.dada | wc -l)" -eq 2 ] || RC=1
for f in new_t8/*.dada; do cmp_dada "old_clean/$(basename "$f")" "$f" || RC=1; done
[ "$(cat ckpt_resume)" -eq 4 ] || RC=1
result "T8 resume from checkpoint (2 remaining files, identical, checkpoint=4)" $RC

note "T9: determinism (5-rank run twice)"
mkdir -p new_t9 && $MPIRUN -n 5 $NEWBIN -c clean.conf -o "$WORK/new_t9" -q -v 1 >/dev/null
cmp_dirs new_t2 new_t9; result "T9 repeated run identical" $?

note "T10: disk-striped captures via -F (each rx stream split into two
     time-overlapping counter files, as the meerkat servers store them)"
python3 - <<'PY'
# re-stripe spead_clean: per rx stream, alternate packets between two
# files that both span the whole time range (like /data/inner + /data/outer)
import glob, os
PKT = 96 + 1024
os.makedirs("spead_stripe", exist_ok=True)
streams = {}
for f in sorted(glob.glob("spead_clean/capture_fake_01_??_????")):
    rx = f.split("_")[-2]
    streams.setdefault(rx, b"")
    streams[rx] += open(f, "rb").read()
for rx, data in streams.items():
    pkts = [data[i:i + PKT] for i in range(0, len(data), PKT)]
    for cnt in (0, 1):
        with open(f"spead_stripe/capture_fake_01_{rx}_{cnt:04d}", "wb") as out:
            out.write(b"".join(pkts[cnt::2]))
with open("stripe_files.txt", "w") as out:
    out.write("# comment line and unrelated entries must be ignored\n")
    out.write("/does/not/exist/other_tag_99_00_0000\n\n")
    for f in sorted(glob.glob("spead_stripe/*")):
        out.write(os.path.abspath(f) + "\n")
PY
mkdir -p new_t10
$MPIRUN -n 5 $NEWBIN -c clean.conf -F stripe_files.txt -o "$WORK/new_t10" -q -v 1 >/dev/null
cmp_dirs old_clean new_t10; result "T10 striped overlapping files via -F byte-identical" $?

echo
echo "==============================================="
echo " validation summary: $PASS passed, $FAIL failed"
echo "==============================================="
exit $((FAIL > 0))
