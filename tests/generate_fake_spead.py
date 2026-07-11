#!/usr/bin/env python3
"""Generate synthetic MeerKAT F-engine SPEAD capture files for testing.

Produces the same on-disk format the capture nodes write (and the
`distribute` code reads): a stream of 1120-byte packets, each a 96-byte
SPEAD header (8-byte header + 11 big-endian 64-bit item descriptors)
followed by a 1024-byte payload.  Packets are distributed round-robin
over `--n-rx` receive-buffer streams and each stream is split into
`--n-cnt` counter files named

    capture_{tag}_{bridge:02d}_{rx:02d}_{cnt:04d}[.zst]

which matches the tag regex ("{tag}_{bridge:02d}") and the rx/cnt
filename fields the C code parses.  Files are time-ordered, as the
binary searches in the reader require.

Payloads are deterministic functions of (timestamp id, fengine id,
channel, heap offset) so runs are reproducible and outputs comparable.

With --compress, files are written in the zstd *seekable* format
(independent frames plus a seek-table skippable frame), built with the
zstd CLI, as used for real captures.

Also emits a libconfig-style config file usable by both the old and the
new distribute code.
"""

import argparse
import json
import os
import random
import struct
import subprocess
import sys

PAYLOAD_SIZE = 1024
HEADER_SIZE = 96
PACKET_SIZE = HEADER_SIZE + PAYLOAD_SIZE
N_HEAPS_PER_FENG = 4  # "frames" per fengine and timestamp in the C code

# SPEAD item IDs (64_48 mode)
ID_HEAP_COUNTER = 0x1
ID_HEAP_SIZE = 0x2
ID_HEAP_OFFSET = 0x3
ID_PAYLOAD_SIZE = 0x4
ID_TIMESTAMP = 0x1600
ID_FENG_ID = 0x4101
ID_FREQUENCY = 0x4103
ID_PAYLOAD_PTR = 0x4300

ZSTD_SKIPPABLE_MAGIC = 0x184D2A5E
ZSTD_SEEKABLE_MAGIC = 0x8F92EAB1


def descriptor(item_id, value, is_value=1):
    """One 8-byte big-endian SPEAD item descriptor: 1b flag, 15b id, 48b value."""
    return struct.pack(">Q", (is_value << 63) | (item_id << 48) | (value & ((1 << 48) - 1)))


def spead_packet(ts_value, feid, chan, heap_offset_idx, heap_size, payload):
    hdr = struct.pack(">BBBBHH", 0x53, 4, 2, 6, 0, 11)  # magic 'S', v4, 64_48, 11 items
    items = [
        descriptor(ID_HEAP_COUNTER, 0),
        descriptor(ID_HEAP_SIZE, heap_size),
        descriptor(ID_HEAP_OFFSET, heap_offset_idx * PAYLOAD_SIZE),
        descriptor(ID_PAYLOAD_SIZE, PAYLOAD_SIZE),
        descriptor(ID_TIMESTAMP, ts_value),
        descriptor(ID_FENG_ID, feid),
        descriptor(ID_FREQUENCY, chan),
        descriptor(ID_PAYLOAD_PTR, 0, is_value=0),
        descriptor(0, 0, is_value=0),
        descriptor(0, 0, is_value=0),
        descriptor(0, 0, is_value=0),
    ]
    pkt = hdr + b"".join(items) + payload
    assert len(pkt) == PACKET_SIZE
    return pkt


def payload_bytes(ts_id, feid, chan, heap_offset_idx, seed):
    key = (
        (seed & 0xFFFF) << 46
        | (ts_id & 0x3FFFFFF) << 20
        | (feid & 0xFF) << 12
        | (chan & 0xFF) << 4
        | (heap_offset_idx & 0xF)
    )
    return random.Random(key).randbytes(PAYLOAD_SIZE)


def write_seekable_zst(path, data, frame_bytes, level=3):
    """Write `data` as a zstd seekable-format file using independent frames."""
    frames = []
    with open(path, "wb") as out:
        for off in range(0, len(data), frame_bytes):
            chunk = data[off : off + frame_bytes]
            comp = subprocess.run(
                ["zstd", "-q", f"-{level}", "-c"],
                input=chunk,
                stdout=subprocess.PIPE,
                check=True,
            ).stdout
            out.write(comp)
            frames.append((len(comp), len(chunk)))
        # seek table: skippable frame, no per-frame checksums
        table = b"".join(struct.pack("<II", c, d) for c, d in frames)
        footer = struct.pack("<IBI", len(frames), 0, ZSTD_SEEKABLE_MAGIC)
        content = table + footer
        out.write(struct.pack("<II", ZSTD_SKIPPABLE_MAGIC, len(content)))
        out.write(content)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--outdir", required=True, help="directory for the SPEAD files")
    ap.add_argument("--tag", default="fake")
    ap.add_argument("--bridge", type=int, default=1)
    ap.add_argument("--n-feng", type=int, default=4)
    ap.add_argument("--channel-mode", type=int, default=4096)
    ap.add_argument("--nchan-per-bridge", type=int, default=64)
    ap.add_argument("--first-ts-id", type=int, default=1000,
                    help="first timestamp id (timestamp = id * delta_t) present in the data")
    ap.add_argument("--n-ts", type=int, default=68, help="number of timestamp ids to generate")
    ap.add_argument("--n-rx", type=int, default=12,
                    help="number of rx buffer streams (the old code requires 12)")
    ap.add_argument("--n-cnt", type=int, default=2, help="counter files per rx stream")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--drop-fraction", type=float, default=0.0,
                    help="fraction of packets to drop (creates gaps)")
    ap.add_argument("--dup-fraction", type=float, default=0.0,
                    help="fraction of packets to duplicate into another rx stream")
    ap.add_argument("--compress", action="store_true", help="write zstd seekable .zst files")
    ap.add_argument("--frame-pkts", type=int, default=256,
                    help="packets per zstd frame when compressing")
    # config emission
    ap.add_argument("--config-out", help="write a distribute config file here")
    ap.add_argument("--dest-dir", help="DADA output dir to put in the config")
    ap.add_argument("--start-ts-id", type=int, default=None,
                    help="config start timestamp id (default: first-ts-id + 2)")
    ap.add_argument("--end-ts-id", type=int, default=None,
                    help="config end timestamp id (default: start + 64)")
    ap.add_argument("--ts-per-file", type=int, default=16)
    args = ap.parse_args()

    if args.channel_mode % 64 != 0 or args.nchan_per_bridge * 64 != args.channel_mode:
        sys.exit("need nchan_per_bridge * 64 == channel_mode")

    delta_t = args.channel_mode * 2 * 256
    pkts_per_heap = args.nchan_per_bridge // N_HEAPS_PER_FENG  # payloads per frame
    heap_size = pkts_per_heap * PAYLOAD_SIZE
    first_chan = args.bridge * args.nchan_per_bridge

    os.makedirs(args.outdir, exist_ok=True)

    rng_drop = random.Random(args.seed * 7 + 1)
    rng_dup = random.Random(args.seed * 7 + 2)

    start_ts_id = args.start_ts_id if args.start_ts_id is not None else args.first_ts_id + 2
    end_ts_id = args.end_ts_id if args.end_ts_id is not None else start_ts_id + 64

    streams = [[] for _ in range(args.n_rx)]  # rx -> list of packets
    n_pkts = n_dropped = n_duped = n_dropped_in_range = 0
    pkt_idx = 0
    for ts_id in range(args.first_ts_id, args.first_ts_id + args.n_ts):
        ts_value = ts_id * delta_t
        for feid in range(args.n_feng):
            for heap in range(N_HEAPS_PER_FENG):
                chan = first_chan + heap * pkts_per_heap
                for off in range(pkts_per_heap):
                    rx = pkt_idx % args.n_rx
                    pkt_idx += 1
                    if args.drop_fraction > 0 and rng_drop.random() < args.drop_fraction:
                        n_dropped += 1
                        if start_ts_id <= ts_id < end_ts_id:
                            n_dropped_in_range += 1
                        continue
                    pkt = spead_packet(
                        ts_value, feid, chan, off, heap_size,
                        payload_bytes(ts_id, feid, chan, off, args.seed),
                    )
                    streams[rx].append(pkt)
                    n_pkts += 1
                    if args.dup_fraction > 0 and rng_dup.random() < args.dup_fraction:
                        streams[(rx + 1) % args.n_rx].append(pkt)
                        n_duped += 1

    ext = ".zst" if args.compress else ""
    files = []
    for rx, pkts in enumerate(streams):
        # split the time-ordered stream into n_cnt contiguous counter files
        per = (len(pkts) + args.n_cnt - 1) // args.n_cnt
        for cnt in range(args.n_cnt):
            chunk = pkts[cnt * per : (cnt + 1) * per]
            name = f"capture_{args.tag}_{args.bridge:02d}_{rx:02d}_{cnt:04d}{ext}"
            path = os.path.join(args.outdir, name)
            data = b"".join(chunk)
            if args.compress:
                write_seekable_zst(path, data, args.frame_pkts * PACKET_SIZE)
            else:
                with open(path, "wb") as f:
                    f.write(data)
            files.append({"name": name, "rx": rx, "cnt": cnt, "packets": len(chunk)})

    manifest = {
        "tag": args.tag, "bridge": args.bridge, "n_feng": args.n_feng,
        "channel_mode": args.channel_mode, "nchan_per_bridge": args.nchan_per_bridge,
        "delta_t": delta_t, "first_ts_id": args.first_ts_id, "n_ts": args.n_ts,
        "start_ts_id": start_ts_id, "end_ts_id": end_ts_id,
        "ts_per_file": args.ts_per_file, "seed": args.seed,
        "packets_written": n_pkts, "packets_dropped": n_dropped,
        "packets_dropped_in_range": n_dropped_in_range,
        "packets_duplicated": n_duped, "compressed": args.compress,
        "files": files,
    }
    with open(os.path.join(args.outdir, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)

    if args.config_out:
        if not args.dest_dir:
            sys.exit("--config-out requires --dest-dir")
        cfg = f"""sourcedata =
{{
    source_dir = "{os.path.abspath(args.outdir)}/"
    tag = "{args.tag}"
    bridge = {args.bridge}
    start_timestamp = {float(start_ts_id * delta_t)}
    end_timestamp = {float(end_ts_id * delta_t)}
}}

destdata =
{{
    dest_dir = "{os.path.abspath(args.dest_dir)}"
    tag = "{args.tag.upper()}"
    date = "2026-07-07-00:00:00"
    timestamp_per_dada_file = {args.ts_per_file}
}}

observation =
{{
    synctime = 1717450696.0
    source = "J1656.5-2733"
    ra = "16:56:30.09"
    dec = "-27:34:15.8"
    obs_id = "20260707-0001"
    bandwidth = 856000000.0
    channel_mode = {args.channel_mode}
    central_frequency = 1283895507.8125
    receiver = "L-band"
    nchan_per_bridge = {args.nchan_per_bridge}
    n_feng = {args.n_feng}
}}
"""
        with open(args.config_out, "w") as f:
            f.write(cfg)

    print(f"wrote {len(files)} files to {args.outdir}: "
          f"{n_pkts} packets ({n_dropped} dropped, {n_duped} duplicated), "
          f"ts ids [{args.first_ts_id}, {args.first_ts_id + args.n_ts})")
    print(f"config range: ts ids [{start_ts_id}, {end_ts_id}) -> "
          f"{(end_ts_id - start_ts_id) // args.ts_per_file} DADA files "
          f"of {args.ts_per_file} ts each"
          + ("" if (end_ts_id - start_ts_id) % args.ts_per_file == 0 else " plus a short last file"))


if __name__ == "__main__":
    main()
