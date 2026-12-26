"""Reduce private N0 traces. Usage: fex_n0.py RUN FDE_TSV FRESH_PRIVATE_DIR."""
import bisect
import csv
import json
import os
from pathlib import Path
import sys

import numpy as np


def load_sites(path, ranges):
    rows = []
    starts = [a for a, _ in ranges]
    for line in path.read_text().splitlines():
        key, pc, length, code = line.split('\t')
        pc, length = int(pc), int(length)
        if int(key) != len(rows) or not 0 <= length <= 255 or len(bytes.fromhex(code)) > 4096:
            raise ValueError("invalid site")
        owner = bisect.bisect_right(starts, pc) - 1
        if owner < 0 or pc >= ranges[owner][1]:
            owner = -1
        rows.append(dict(id=int(key), pc=pc, hex=code, insns=length, function=owner))
    return rows


def decode(words, lengths, times):
    ids, retired = words >> 9, words & 255
    first = (words & 256) != 0
    if not len(words) or not first[0] or first.sum() != len(times) or ids.max() >= len(lengths):
        raise ValueError("invalid call boundaries")
    sizes = lengths[ids]
    if np.any(retired > sizes) or np.any((retired[:-1] != sizes[:-1]) & ~first[1:]):
        raise ValueError("invalid retired prefix")
    return ids, retired, first, retired == sizes


def validate_window(run, frames):
    inputs = json.loads((run / 'inputs.json').read_text())
    first = inputs['load'] + inputs['skip']
    count = inputs['frames']
    if first < 2 or count < 1 or len(frames) != count or any(
            int(row['sequence']) != first + i for i, row in enumerate(frames)):
        raise ValueError("incomplete window")
    manifest = run / 'n0.json'
    if manifest.exists():
        info = json.loads(manifest.read_text())
        if (info['first'], info['last']) != (first, first + count - 1):
            raise ValueError("wrong diagnostic window")


def main(run, fde, out):
    os.umask(0o077)
    ranges = [] if str(fde) == "-" else [tuple(map(int, line.split())) for line in fde.read_text().splitlines()]
    if (not ranges and str(fde) != "-") or any(a >= b or (i and a < ranges[i-1][1]) for i, (a, b) in enumerate(ranges)):
        raise ValueError("nonoverlapping sorted [start,end) pairs required")
    sites = load_sites(run / 'n0-sites.tsv', ranges)
    lengths = np.array([x['insns'] for x in sites], dtype=np.uint32)
    hits, full, charges = np.zeros((3, len(sites)), dtype=np.int64)
    out.mkdir(mode=0o700)
    lines = []
    with (run / 'frames.csv').open() as f:
        frames = list(csv.DictReader(f))
    validate_window(run, frames)
    for row in frames:
        seq = int(row['sequence'])
        words = np.fromfile(run / f'n0-{seq}.bin', dtype='<u4')
        times = np.fromfile(run / f'n0-{seq}.ns', dtype='<u8')
        ids, retired, first, complete = decode(words, lengths, times)
        if len(words) != int(row['block_exits']) or len(times) != int(row['calls']):
            raise ValueError("entry count mismatch")
        if abs(int(times.sum()) - int(row['fex_ns'])) > len(times) + 1:
            raise ValueError("call durations disagree with frame timer")
        n = int(retired.sum())
        if n > int(row['native']):
            raise ValueError("retired exceeds native count")
        hits += np.bincount(ids, minlength=len(sites))
        full += np.bincount(ids, weights=complete, minlength=len(sites)).astype(np.int64)
        charges += np.bincount(ids, weights=retired, minlength=len(sites)).astype(np.int64)
        lines.append(dict(frame=seq, blocks=len(words), calls=len(times), retired=n,
                          charged=int(row['charged']), native_outside=int(row['native'])-n,
                          short=len(words)-int(complete.sum()), zero=int((retired == 0).sum())))
    with (out / 'blocks.jsonl').open('x') as f:
        for i, site in enumerate(sites):
            if hits[i]:
                print(json.dumps(dict(**site, hits=int(hits[i]), full=int(full[i]), retired=int(charges[i]))), file=f)
    with (out / 'frames.csv').open('x', newline='') as f:
        w = csv.DictWriter(f, list(lines[0]))
        w.writeheader()
        w.writerows(lines)
    print('sites', len(sites), 'active', np.count_nonzero(hits), 'hits', hits.sum(), 'retired', charges.sum())


if __name__ == '__main__':
    main(*map(Path, sys.argv[1:]))
