"""Summarize a private --trace-menu directory. Requires a neutral run through frame 1843."""
import argparse
import csv
import json
import math
from pathlib import Path
import struct
import zlib


def number(value):
    return struct.unpack("<f", struct.pack("<f", float(value)))[0]


def analyze_inputs(root, seq):
    buf = (root / f"{seq}.fragment1.bin").read_bytes()
    words = struct.unpack("<364f", buf)
    sites = {}
    with (root / f"{seq}.math.csv").open(newline="") as stream:
        for caller, op, arg, divisor in csv.reader(stream):
            sites.setdefault((caller, op), []).append((number(arg), number(divisor) if divisor else None))

    # Find the seven groups by their call layout and phase offsets, independently
    # of the guest load address. Never guess between ambiguous call sites.
    angles = []
    positions = []
    for (_, op), values in sites.items():
        if op == "sinf" and len(values) == 28:
            phase = values[1][0]
            if all(values[4*i+1+j][0] == number(phase + 46*i + 23*j)
                   for i in range(7) for j in range(3)):
                angles.append((values[0][0], phase))
        if op == "fmodf" and len(values) == 21 and all(y == 280 for x, y in values):
            ys = [number(230 - math.fmod(x, y)) for x, y in values]
            if ys == list(words[97:180:4]):
                positions.append(ys[-3:])
    if len(angles) != 1 or len(positions) != 1:
        raise ValueError(f"frame {seq}: ambiguous or missing background trace")
    t, phase = angles[0]
    return dict(sequence=seq, time=t, phase=phase, y=positions[0],
                linear=phase == number(0.3 * t), squared=phase == number(t * t))


def blue_mean(path):
    size = 3840 * 2160 * 4
    decoder = zlib.decompressobj()
    if path.stat().st_size > size + 65536:
        raise ValueError(f"oversized frame {path.name}")
    rgba = decoder.decompress(path.read_bytes(), size + 1)
    if len(rgba) != size or not decoder.eof or decoder.unused_data:
        raise ValueError(f"invalid frame {path.name}")
    return sum(sum(rgba[(3840*y+3438)*4+2:(3840*y+3666)*4:4]) for y in range(102, 456)) / (228*354)


def summarize(root):
    frames = [analyze_inputs(root, i) for i in range(1829, 1834)]
    blue = [blue_mean(root / f"{i}.rgba.z") for i in range(1830, 1844)]
    return dict(frames=frames, blue_1830_to_1843=blue,
                max_blue_step=max(abs(x-y) for x, y in zip(blue, blue[1:])),
                max_y_step=max(abs(x-y) for a, b in zip(frames, frames[1:])
                               for x, y in zip(a["y"], b["y"])))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(summarize(args.directory), indent=2, allow_nan=False))
    except (ValueError, OSError, csv.Error, struct.error, OverflowError, zlib.error) as error:
        parser.error(str(error))
