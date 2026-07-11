#!/usr/bin/env python3
"""Verify DADA files produced from synthetic SPEAD data.

Independently recomputes every expected payload from the generator's
deterministic payload function and byte-compares it against the DADA
file contents at the TAFTP position the distribute code should have
used. Usage:

    verify_dada.py <manifest.json> <dada_dir>
"""

import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate_fake_spead import payload_bytes, PAYLOAD_SIZE, N_HEAPS_PER_FENG

DADA_HDR = 4096


def main():
    # optional: --expect N  (exactly N mismatches are expected, e.g. the
    # number of dropped packets that were gap-filled from neighbours)
    expect = 0
    argv = sys.argv[1:]
    if "--expect" in argv:
        i = argv.index("--expect")
        expect = int(argv[i + 1])
        del argv[i : i + 2]
    manifest_path, dada_dir = argv[0], argv[1]
    with open(manifest_path) as f:
        m = json.load(f)

    delta_t = m["delta_t"]
    n_feng = m["n_feng"]
    nchan = m["nchan_per_bridge"]
    pkts_per_heap = nchan // N_HEAPS_PER_FENG
    frame_size = pkts_per_heap * PAYLOAD_SIZE
    feng_size = N_HEAPS_PER_FENG * frame_size
    ts_size = n_feng * feng_size
    first_chan = m["bridge"] * nchan

    files = sorted(glob.glob(os.path.join(dada_dir, "*.dada")))
    if not files:
        sys.exit(f"no .dada files in {dada_dir}")

    total = bad = 0
    n_ts_covered = 0
    for path in files:
        file_ts = int(os.path.basename(path).rsplit("_", 1)[1].removesuffix(".dada"))
        file_ts_id = file_ts // delta_t
        size = os.path.getsize(path)
        n_ts = (size - DADA_HDR) // ts_size
        n_ts_covered += n_ts
        with open(path, "rb") as f:
            data = f.read()
        for ts_idx in range(n_ts):
            ts_id = file_ts_id + ts_idx
            for feid in range(n_feng):
                for heap in range(N_HEAPS_PER_FENG):
                    chan = first_chan + heap * pkts_per_heap
                    for off in range(pkts_per_heap):
                        pos = (DADA_HDR + ts_idx * ts_size + feid * feng_size
                               + heap * frame_size + off * PAYLOAD_SIZE)
                        expected = payload_bytes(ts_id, feid, chan, off, m["seed"])
                        total += 1
                        if data[pos:pos + PAYLOAD_SIZE] != expected:
                            bad += 1
                            if bad <= 5:
                                print(f"MISMATCH {os.path.basename(path)} ts_id={ts_id} "
                                      f"feid={feid} heap={heap} off={off}")
    print(f"{len(files)} dada files, {n_ts_covered} timestamps, "
          f"{total} payloads checked, {bad} mismatches (expected {expect})")
    sys.exit(0 if bad == expect else 1)


if __name__ == "__main__":
    main()
