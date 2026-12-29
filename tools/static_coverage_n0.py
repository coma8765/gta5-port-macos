"""Offline instruction visits from a private N0 recording, never call counts."""
from collections import Counter
import csv
import json
import re

import numpy as np

import fex_n0
from fex_regions_aot import LIMIT, decoder


def _addresses(site, data, base):
    pc, code = site['pc'], bytes.fromhex(site['hex'])
    offset = pc - base
    if not 0 < pc < LIMIT or pc + len(code) > LIMIT:
        raise ValueError('invalid publication range')
    if offset < len(data) and offset + len(code) > 0:
        if offset < 0 or data[offset:offset + len(code)] != code:
            raise ValueError('publication does not match image')
    ops = list(decoder.disasm(code, pc))
    if sum(op.size for op in ops) != len(code):
        raise ValueError('undecodable publication')
    # N0 may count a final instruction whose bytes cross a page and are
    # omitted from the publication. Check that case against the bound RX.
    end = pc + len(code)
    if len(ops) + 1 == site['insns'] and base <= pc <= end < base + len(data):
        op = next(decoder.disasm(data[end-base:end-base+15], end, 1), None)
        if op and end % 4096 + op.size > 4096:
            ops.append(op)
    if len(ops) != site['insns']:
        raise ValueError('publication instruction count mismatch')
    return [op.address for op in ops]


def observations(run, data, base, first, last, executable_sha256):
    """Validate the full run and return [absolute PC, visits] for first..last."""
    source = json.loads((run / 'inputs.json').read_bytes())['image']
    if not re.fullmatch('[0-9a-f]{64}', source) or source != executable_sha256:
        raise ValueError('recording executable mismatch')
    with (run / 'frames.csv').open() as stream:
        frames = list(csv.DictReader(stream))
    fex_n0.validate_window(run, frames)
    if not int(frames[0]['sequence']) <= first <= last <= int(frames[-1]['sequence']):
        raise ValueError('reference window outside recording')
    sites = fex_n0.load_sites(run / 'n0-sites.tsv', [])
    lengths = np.array([site['insns'] for site in sites], dtype=np.uint32)
    prefixes = Counter()
    for row in frames:
        seq = int(row['sequence'])
        events, durations = run / f'n0-{seq}.bin', run / f'n0-{seq}.ns'
        if (events.stat().st_size != 4 * int(row['block_exits']) or
                durations.stat().st_size != 8 * int(row['calls'])):
            raise ValueError('N0 stream size mismatch')
        words = np.fromfile(events, dtype='<u4')
        times = np.fromfile(durations, dtype='<u8')
        ids, retired, _, _ = fex_n0.decode(words, lengths, times)
        if (abs(int(times.sum()) - int(row['fex_ns'])) > len(times) + 1 or
                int(retired.sum()) > int(row['native'])):
            raise ValueError('N0 frame totals disagree')
        if first <= seq <= last:
            keys, counts = np.unique((ids << 8) | retired, return_counts=True)
            prefixes.update(dict(zip(keys.tolist(), counts.tolist())))

    visits = Counter()
    for site in sites:
        addresses = _addresses(site, data, base)
        hits = 0
        for length in range(len(addresses), 0, -1):
            hits += prefixes[(site['id'] << 8) | length]
            if hits:
                visits[addresses[length-1]] += hits
    return [[pc, visits[pc]] for pc in sorted(visits)]
